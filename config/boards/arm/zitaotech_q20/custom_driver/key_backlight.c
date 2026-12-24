/*
 * Copyright (c) 2023 ZitaoTech
 *
 * SPDX-License-Identifier: MIT
 *
 * Key backlight and layer indicator. ZMK's &bl behavior keeps the level, on/off, idle and saved
 * state; this driver lights the LEDs from it:
 *   key_backlight LEDs: the backlight level on every layer
 *   layer_indicator LEDs: the backlight level on layer 0, blink on layer 1, breathe on layer 2,
 *     double flash on layer 3 (system)
 * All of them are off while the keyboard is idle.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <zmk/activity.h>
#include <zmk/backlight.h>
#include <zmk/keymap.h>

#include "led_duty.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define SYSTEM_LAYER 3

/* How often the LEDs are updated: on layer 0, and while a layer effect runs */
#define UPDATE_MS 100
#define EFFECT_UPDATE_MS 20

#define LEVEL_HIGH 100
#define LEVEL_LOW 10

/* Layer 1 blink: half period */
#define BLINK_INTERVAL_MS 500

/* Layer 2 breathe: LEVEL_LOW to LEVEL_HIGH and back, BREATHE_STEP per update */
#define BREATHE_STEP 5
#define BREATHE_HALF_STEPS ((LEVEL_HIGH - LEVEL_LOW) / BREATHE_STEP)

/* Layer 3 double flash: on, off, on, long off */
static const uint16_t double_flash_steps_ms[] = {100, 100, 100, 700};

/*
 * The effects peak at the backlight level, but at least at PEAK_MIN (about 4% duty) so they can
 * still be told apart; their dim phases scale down with it.
 */
#define PEAK_MIN 20

struct led_group {
    const struct device *dev;
    int count;
    int duty; /* last duty written, -1 before the first */
};

#define CHILD_COUNT(node_id) +1
#define LED_GROUP(node_id)                                                                         \
    { .dev = DEVICE_DT_GET(node_id), .count = DT_FOREACH_CHILD(node_id, CHILD_COUNT), .duty = -1 }

static struct led_group key_leds = LED_GROUP(DT_CHOSEN(zmk_key_backlight));
static struct led_group layer_leds = LED_GROUP(DT_CHOSEN(zmk_layer_indicator));

static void update_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(update_work, update_work_handler);

static int effect_layer = -1;
static bool effect_active;
static int64_t effect_start_ms;

/*
 * The saved backlight state is only read back by settings_load() in main(), after this driver
 * starts. Before that the state is the default, so wait for the settings commit.
 */
static bool settings_loaded = !IS_ENABLED(CONFIG_SETTINGS);

#if IS_ENABLED(CONFIG_SETTINGS)
static int key_backlight_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                      void *cb_arg) {
    return -ENOENT; /* nothing is saved, the commit only tells that the settings are loaded */
}

static int key_backlight_settings_commit(void) {
    settings_loaded = true;
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(key_backlight, "key_backlight", NULL, key_backlight_settings_set,
                               key_backlight_settings_commit, NULL);
#endif

static void write_duty(struct led_group *leds, uint8_t duty) {
    if (duty == leds->duty) {
        return;
    }
    leds->duty = duty;

    for (int i = 0; i < leds->count; i++) {
        int err = led_set_brightness(leds->dev, i, duty);
        if (err < 0) {
            LOG_ERR("Failed to set %s LED %d: %d", leds->dev->name, i, err);
        }
    }
}

/* The mouse layer comes and goes with the trackpad movement and is not indicated */
static int indicated_layer(void) {
    for (int layer = SYSTEM_LAYER; layer > 0; layer--) {
        if (zmk_keymap_layer_active(layer)) {
            return layer;
        }
    }
    return 0;
}

/* Effect level (0-100, relative to the peak) t milliseconds after the layer came on */
static uint8_t effect_level(int layer, int64_t t) {
    switch (layer) {
    case 1: {
        /* Starts with the opposite of layer 0 and a half phase, so the change shows at once */
        bool first_phase = ((t + BLINK_INTERVAL_MS / 2) / BLINK_INTERVAL_MS) % 2 == 0;

        return first_phase == zmk_backlight_is_on() ? LEVEL_LOW : LEVEL_HIGH;
    }

    case 2: {
        int phase = (t / EFFECT_UPDATE_MS) % (2 * BREATHE_HALF_STEPS);

        if (phase >= BREATHE_HALF_STEPS) {
            phase = 2 * BREATHE_HALF_STEPS - phase;
        }
        return LEVEL_LOW + phase * BREATHE_STEP;
    }

    case SYSTEM_LAYER: {
        int period = 0;

        for (int i = 0; i < ARRAY_SIZE(double_flash_steps_ms); i++) {
            period += double_flash_steps_ms[i];
        }

        int pos = t % period;
        int step = 0;

        while (pos >= double_flash_steps_ms[step]) {
            pos -= double_flash_steps_ms[step++];
        }
        return step % 2 == 0 ? LEVEL_HIGH : LEVEL_LOW;
    }

    default:
        return 0;
    }
}

static void update_work_handler(struct k_work *work) {
    if (!settings_loaded) {
        k_work_reschedule(&update_work, K_MSEC(UPDATE_MS));
        return;
    }

    int64_t now = k_uptime_get();
    int layer = indicated_layer();
    bool active = zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE;

    if (layer != effect_layer || active != effect_active) {
        effect_layer = layer;
        effect_active = active;
        effect_start_ms = now;
    }

    uint8_t backlight_duty = led_duty(zmk_backlight_get_brt()); /* 0 while off or idle */
    uint8_t layer_duty = backlight_duty;

    if (layer != 0) {
        uint8_t peak = MAX(zmk_backlight_calc_brt(0), PEAK_MIN); /* the level, also while off */

        layer_duty = active ? led_duty(effect_level(layer, now - effect_start_ms) * peak / 100) : 0;
    }

    write_duty(&key_leds, backlight_duty);
    write_duty(&layer_leds, layer_duty);

    k_work_reschedule(&update_work, K_MSEC(layer != 0 && active ? EFFECT_UPDATE_MS : UPDATE_MS));
}

static int key_backlight_init(void) {
    if (!device_is_ready(key_leds.dev) || !device_is_ready(layer_leds.dev)) {
        LOG_ERR("Key backlight LEDs not ready");
        return -ENODEV;
    }

    k_work_reschedule(&update_work, K_MSEC(UPDATE_MS));
    return 0;
}

SYS_INIT(key_backlight_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

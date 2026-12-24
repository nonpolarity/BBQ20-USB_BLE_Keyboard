/*
 * Copyright (c) 2023 ZitaoTech
 *
 * SPDX-License-Identifier: MIT
 *
 * Indicator LED under the four big buttons of the BBQ20. It combines the BBQ10 Pro layer effects
 * and trackpad LED states on the Q20's single indicator LED:
 *   layer 1: blink, layer 2: breathe, layer 3 (system): double flash;
 *   layer 0: on in scroll mode (Scroll Lock), a short flash every second on USB output, else off.
 * It turns off after CONFIG_INDICATOR_LED_IDLE_TIMEOUT without a key press or trackpad movement.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>

#include <zmk/backlight.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/hid_indicators.h>
#include <zmk/keymap.h>

#include "a320.h"
#include "led_duty.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

BUILD_ASSERT(DT_HAS_CHOSEN(zmk_indicator_led),
             "indicator_led: No zmk,indicator_led chosen node found");

static const struct device *const led_dev = DEVICE_DT_GET(DT_CHOSEN(zmk_indicator_led));

#define CHILD_COUNT(...) +1
#define DT_NUM_CHILD(node_id) (DT_FOREACH_CHILD(node_id, CHILD_COUNT))
#define INDICATOR_LED_NUM_LEDS (DT_NUM_CHILD(DT_CHOSEN(zmk_indicator_led)))

#define HID_INDICATORS_SCROLL_LOCK (1 << 2)

#define TICK_MS 20

#define LEVEL_HIGH 100
#define LEVEL_LOW 10

/* Layer 1 blink: half period */
#define BLINK_INTERVAL_MS 500

/* Layer 2 breathe: LEVEL_LOW to LEVEL_HIGH and back, BREATHE_STEP per tick */
#define BREATHE_STEP 5
#define BREATHE_HALF_TICKS ((LEVEL_HIGH - LEVEL_LOW) / BREATHE_STEP)

/* Layer 3 double flash: on, off, on, long off (ms) */
static const uint16_t double_flash_steps_ms[] = {100, 100, 100, 700};

/* USB output: on for USB_FLASH_ON_MS every USB_FLASH_PERIOD_MS */
#define USB_FLASH_ON_MS 100
#define USB_FLASH_PERIOD_MS 1000

/*
 * The effects peak at the key backlight brightness, but at least at PEAK_MIN (about 4% duty) so
 * they can still be told apart; their dim phases scale down with it.
 */
#define PEAK_MIN 20

#define IDLE_TIMEOUT_MS CONFIG_INDICATOR_LED_IDLE_TIMEOUT

static struct k_work_delayable tick_work;

static uint8_t peak = PEAK_MIN;
static int last_duty = -1;
static int prev_layer = -1;
static int64_t effect_start_ms = 0;

static int64_t last_activity_ms = 0;
static uint32_t last_motion_counts = 0;
static enum zmk_transport last_transport;
static atomic_t key_activity = ATOMIC_INIT(0);

/*
 * The saved backlight brightness is only read back by settings_load() in main(), after this driver
 * starts. Before that zmk_backlight_get_brt() returns the default, so wait for the settings commit.
 */
static bool settings_loaded = !IS_ENABLED(CONFIG_SETTINGS);

#if IS_ENABLED(CONFIG_SETTINGS)
static int indicator_led_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                      void *cb_arg) {
    return -ENOENT; /* nothing is saved, the commit only tells that the settings are loaded */
}

static int indicator_led_settings_commit(void) {
    settings_loaded = true;
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(indicator_led, "indicator_led", NULL, indicator_led_settings_set,
                               indicator_led_settings_commit, NULL);
#endif

static void write_duty(uint8_t duty) {
    if (duty == last_duty) {
        return;
    }
    last_duty = duty;

    for (int i = 0; i < INDICATOR_LED_NUM_LEDS; i++) {
        int err = led_set_brightness(led_dev, i, duty);
        if (err < 0) {
            LOG_ERR("Failed to set indicator LED[%d] brightness: %d", i, err);
        }
    }
}

static int key_activity_listener(const zmk_event_t *eh) {
    atomic_set(&key_activity, 1);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(indicator_led_activity, key_activity_listener);
ZMK_SUBSCRIPTION(indicator_led_activity, zmk_position_state_changed);

/* Key presses (the trackpad press too), trackpad movement and USB / BLE switches count as activity */
static bool is_idle(int64_t now, enum zmk_transport transport) {
    uint32_t motion = a320_motion_counts();

    if (atomic_clear(&key_activity) || motion != last_motion_counts ||
        transport != last_transport) {
        last_activity_ms = now;
    }
    last_motion_counts = motion;
    last_transport = transport;

    return IDLE_TIMEOUT_MS > 0 && now - last_activity_ms >= IDLE_TIMEOUT_MS;
}

/* Effect level (0-100, relative to the peak) for the layer and output state */
static uint8_t effect_level(int layer, int64_t t, bool scroll, bool usb) {
    switch (layer) {
    case 0:
        if (scroll) {
            return LEVEL_HIGH;
        }
        if (usb) {
            return (t % USB_FLASH_PERIOD_MS) < USB_FLASH_ON_MS ? LEVEL_HIGH : 0;
        }
        return 0;

    case 1:
        return ((t / BLINK_INTERVAL_MS) % 2) ? LEVEL_LOW : LEVEL_HIGH;

    case 2: {
        int32_t phase = (t / TICK_MS) % (2 * BREATHE_HALF_TICKS);

        if (phase >= BREATHE_HALF_TICKS) {
            phase = 2 * BREATHE_HALF_TICKS - phase;
        }
        return LEVEL_LOW + phase * BREATHE_STEP;
    }

    case 3: {
        int32_t period = 0;

        for (int i = 0; i < ARRAY_SIZE(double_flash_steps_ms); i++) {
            period += double_flash_steps_ms[i];
        }

        int32_t pos = t % period;

        for (int i = 0; i < ARRAY_SIZE(double_flash_steps_ms); i++) {
            if (pos < double_flash_steps_ms[i]) {
                return (i % 2 == 0) ? LEVEL_HIGH : LEVEL_LOW;
            }
            pos -= double_flash_steps_ms[i];
        }
        return LEVEL_LOW;
    }

    default:
        return 0;
    }
}

static void tick_work_handler(struct k_work *work) {
    if (!settings_loaded) {
        k_work_reschedule(&tick_work, K_MSEC(100));
        return;
    }

    int64_t now = k_uptime_get();
    enum zmk_transport transport = zmk_endpoints_selected().transport;
    int layer = zmk_keymap_highest_layer_active();
    bool scroll = zmk_hid_indicators_get_current_profile() & HID_INDICATORS_SCROLL_LOCK;
    bool usb = transport == ZMK_TRANSPORT_USB;

    /* The backlight reads 0 while it is off or idle; keep the last level then */
    uint8_t brt = zmk_backlight_get_brt();
    if (brt > 0) {
        peak = MAX(brt, PEAK_MIN);
    }

    if (layer != prev_layer) {
        /* Start every layer effect at its bright phase */
        prev_layer = layer;
        effect_start_ms = now;
        last_activity_ms = now;
    }

    if (is_idle(now, transport)) {
        write_duty(0);
    } else {
        int64_t t = layer == 0 ? now : now - effect_start_ms;
        uint8_t level = effect_level(layer, t, scroll, usb);

        write_duty(led_duty(level * peak / 100));
    }

    k_work_reschedule(&tick_work, K_MSEC(TICK_MS));
}

static int indicator_led_init(void) {
    if (!device_is_ready(led_dev)) {
        LOG_ERR("Indicator LED device not ready");
        return -ENODEV;
    }

    write_duty(0);
    last_activity_ms = k_uptime_get();
    last_motion_counts = a320_motion_counts();
    last_transport = zmk_endpoints_selected().transport;

    k_work_init_delayable(&tick_work, tick_work_handler);
    k_work_reschedule(&tick_work, K_MSEC(100));
    return 0;
}

SYS_INIT(indicator_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/*
 * Copyright (c) 2023 ZitaoTech
 *
 * SPDX-License-Identifier: MIT
 *
 * Trackpad LED:
 *   scroll mode (Scroll Lock): on at the trackpad level
 *   the trackpad level was changed: on at the new level for a few seconds
 *   USB output: a short flash every second
 *   Bluetooth output: off
 * It turns off after CONFIG_TRACKPAD_LED_IDLE_TIMEOUT without a key press or trackpad movement.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/hid_indicators.h>

#include "a320.h"
#include "led_duty.h"
#include "trackpad_led.h"
#include "trackpad_level.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LED_NODE DT_CHOSEN(zmk_trackpad_led)

static const struct device *const led_dev = DEVICE_DT_GET(LED_NODE);

#define CHILD_COUNT(node_id) +1
#define LED_COUNT (DT_FOREACH_CHILD(LED_NODE, CHILD_COUNT))

#define HID_INDICATORS_SCROLL_LOCK (1 << 2)

#define UPDATE_MS 20
#define IDLE_UPDATE_MS 100

#define FLASH_ON_MS 100
#define FLASH_PERIOD_MS 1000
#define FLASH_LEVEL 100

/* How long a new trackpad level is shown */
#define SHOW_LEVEL_MS 5000

#define IDLE_TIMEOUT_MS CONFIG_TRACKPAD_LED_IDLE_TIMEOUT

static void update_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(update_work, update_work_handler);

static int last_duty = -1;
static int64_t show_level_until_ms;

static int64_t last_activity_ms;
static uint32_t last_motion_counts;
static enum zmk_transport last_transport;
static atomic_t key_activity = ATOMIC_INIT(0);

static void write_duty(uint8_t duty) {
    if (duty == last_duty) {
        return;
    }
    last_duty = duty;

    for (int i = 0; i < LED_COUNT; i++) {
        int err = led_set_brightness(led_dev, i, duty);
        if (err < 0) {
            LOG_ERR("Failed to set trackpad LED %d: %d", i, err);
        }
    }
}

static int key_activity_listener(const zmk_event_t *eh) {
    atomic_set(&key_activity, 1);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(trackpad_led_activity, key_activity_listener);
ZMK_SUBSCRIPTION(trackpad_led_activity, zmk_position_state_changed);

/* Key presses, trackpad movement and switching between USB and Bluetooth count as activity */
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

static void update_work_handler(struct k_work *work) {
    int64_t now = k_uptime_get();
    enum zmk_transport transport = zmk_endpoints_selected().transport;
    bool scroll_mode = zmk_hid_indicators_get_current_profile() & HID_INDICATORS_SCROLL_LOCK;
    bool idle = is_idle(now, transport);
    uint8_t level = 0;

    if (!idle) {
        if (scroll_mode || now < show_level_until_ms) {
            level = trackpad_level_get();
        } else if (transport == ZMK_TRANSPORT_USB && now % FLASH_PERIOD_MS < FLASH_ON_MS) {
            level = FLASH_LEVEL;
        }
    }

    write_duty(led_duty(level));
    k_work_reschedule(&update_work, K_MSEC(idle ? IDLE_UPDATE_MS : UPDATE_MS));
}

void trackpad_led_show_level(void) { show_level_until_ms = k_uptime_get() + SHOW_LEVEL_MS; }

static int trackpad_led_init(void) {
    if (!device_is_ready(led_dev)) {
        LOG_ERR("Trackpad LED not ready");
        return -ENODEV;
    }

    last_activity_ms = k_uptime_get();
    k_work_reschedule(&update_work, K_MSEC(UPDATE_MS));
    return 0;
}

SYS_INIT(trackpad_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

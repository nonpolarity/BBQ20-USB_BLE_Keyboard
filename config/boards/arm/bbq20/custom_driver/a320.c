/*
 * A320 optical sensor driver for the BBQ20 (I2C polling, Zephyr input subsystem)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT avago_a320

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>

#include <stdlib.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/hid_indicators_changed.h>

#include "a320.h"

LOG_MODULE_REGISTER(a320, CONFIG_ZMK_LOG_LEVEL);

/* =========================
 * Configurable parameters
 * ========================= */

/*
 * In mouse mode hold the left aA (Shift) to slow the pointer down and the 0 key (Ctrl) to speed it
 * up, like Windows Mouse Keys. Checked by physical position (the 0 key types 0 on the symbol layer);
 * scroll mode is not affected.
 */
#define SLOW_KEY_POSITION 37
#define FAST_KEY_POSITION 38

#ifndef CONFIG_A320_POLL_INTERVAL_MS
#define CONFIG_A320_POLL_INTERVAL_MS 10
#endif

#ifndef CONFIG_A320_TRACKPAD_SCROLL_INTERVAL
#define CONFIG_A320_TRACKPAD_SCROLL_INTERVAL 50
#endif

/* After the finger stops or lifts for this long, drop the scroll movement short of a full step */
#define SCROLL_IDLE_RESET_MS 200

/* Each swipe first moves this many counts, then locks to horizontal or vertical scrolling */
#define SCROLL_AXIS_LOCK_COUNTS 16

/* =========================
 * A320 registers
 * ========================= */

#define A320_REG_MOTION 0x02
#define A320_REG_DELTA_X 0x03
#define A320_REG_DELTA_Y 0x04

#define A320_MOTION_MOT BIT(7)
#define A320_MOTION_OVF BIT(4)

/* =========================
 * HID indicators
 * ========================= */

static zmk_hid_indicators_t current_indicators;
#define HID_INDICATORS_SCROLL_LOCK (1 << 2)
/* Scroll mode follows Scroll Lock only (tap the Call key); Caps Lock does not affect the trackpad */
#define HID_INDICATORS_SCROLL_MODE HID_INDICATORS_SCROLL_LOCK

/* =========================
 * State
 * ========================= */

static bool touched = false;
static bool slow_key_pressed = false;
static bool fast_key_pressed = false;

static int32_t scroll_remainder_x = 0;
static int32_t scroll_remainder_y = 0;
static int64_t scroll_last_motion_ms = 0;

enum scroll_axis { SCROLL_AXIS_NONE, SCROLL_AXIS_X, SCROLL_AXIS_Y };
static enum scroll_axis scroll_axis = SCROLL_AXIS_NONE;

/* Raw motion total, read by the trackpad click behavior to tell a click from a swipe */
static atomic_t motion_counts = ATOMIC_INIT(0);

/* Set by the trackpad click behavior while the trackpad is pressed: count the motion, send nothing */
static bool motion_held = false;

static int16_t slow_remainder_x = 0;
static int16_t slow_remainder_y = 0;

static int32_t pointer_remainder_x = 0;
static int32_t pointer_remainder_y = 0;

struct a320_dev_config {
    struct i2c_dt_spec i2c;
};

struct a320_data {
    const struct device *dev;
    struct k_work_delayable poll_work;
};

/* =========================
 * Key listener (speed keys)
 * ========================= */

static int key_listener_cb(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (!ev)
        return 0;

    if (ev->position == SLOW_KEY_POSITION) {
        slow_key_pressed = ev->state;
    } else if (ev->position == FAST_KEY_POSITION) {
        fast_key_pressed = ev->state;
    }

    return 0;
}

ZMK_LISTENER(a320_key_listener, key_listener_cb);
ZMK_SUBSCRIPTION(a320_key_listener, zmk_position_state_changed);

/* =========================
 * HID indicator listener
 * ========================= */

static int hid_indicators_listener(const zmk_event_t *eh) {
    const struct zmk_hid_indicators_changed *ev = as_zmk_hid_indicators_changed(eh);

    if (ev)
        current_indicators = ev->indicators;

    return ZMK_EV_EVENT_BUBBLE;
}

/* =========================
 * I2C read
 * ========================= */

/*
 * The Q20 has no motion pin wired to the MCU: read the motion register, which latches the deltas,
 * then the deltas, the same register sequence as the original Q20 firmware.
 * Returns 1 with the deltas when the sensor saw motion, 0 when it did not, negative on I2C errors.
 */
static int a320_read_motion(const struct device *dev, int16_t *dx, int16_t *dy) {
    const struct a320_dev_config *cfg = dev->config;
    uint8_t motion, x, y;

    if (i2c_reg_read_byte_dt(&cfg->i2c, A320_REG_MOTION, &motion) < 0)
        return -EIO;

    if (!(motion & A320_MOTION_MOT))
        return 0;

    if (i2c_reg_read_byte_dt(&cfg->i2c, A320_REG_DELTA_X, &x) < 0 ||
        i2c_reg_read_byte_dt(&cfg->i2c, A320_REG_DELTA_Y, &y) < 0)
        return -EIO;

    /* An overflow means the deltas are not valid, drop them */
    if (motion & A320_MOTION_OVF)
        return 0;

    /* Q20 sensor orientation: finger right = +x, finger down = +y */
    *dx = -(int8_t)x;
    *dy = (int8_t)y;

    return 1;
}

/* =========================
 * Scroll accumulation
 * ========================= */

/*
 * In scroll mode the movement is accumulated and one wheel step is sent for every
 * CONFIG_A320_TRACKPAD_SCROLL_INTERVAL counts; the rest is kept for the next read, so slow swipes
 * scroll too. Each swipe scrolls one way only: after SCROLL_AXIS_LOCK_COUNTS counts it locks to the
 * axis it moved more along, until the finger stops or lifts for SCROLL_IDLE_RESET_MS.
 * steps_x / steps_y return the horizontal / vertical wheel steps to send.
 */
static void a320_scroll_steps(int16_t dx, int16_t dy, int64_t now, int32_t *steps_x,
                              int32_t *steps_y) {
    int32_t per_step = CONFIG_A320_TRACKPAD_SCROLL_INTERVAL;

    *steps_x = 0;
    *steps_y = 0;

    if (now - scroll_last_motion_ms > SCROLL_IDLE_RESET_MS) {
        scroll_remainder_x = 0;
        scroll_remainder_y = 0;
        scroll_axis = SCROLL_AXIS_NONE;
    }
    scroll_last_motion_ms = now;

    /* finger right = scroll right; change += to -= to reverse */
    scroll_remainder_x += dx;
    /* finger up = wheel up; change -= to += to reverse */
    scroll_remainder_y -= dy;

    if (scroll_axis == SCROLL_AXIS_NONE) {
        if (MAX(abs(scroll_remainder_x), abs(scroll_remainder_y)) <
            MIN(SCROLL_AXIS_LOCK_COUNTS, per_step)) {
            return;
        }
        scroll_axis =
            abs(scroll_remainder_x) > abs(scroll_remainder_y) ? SCROLL_AXIS_X : SCROLL_AXIS_Y;
    }

    if (scroll_axis == SCROLL_AXIS_X) {
        scroll_remainder_y = 0;
        *steps_x = scroll_remainder_x / per_step;
        scroll_remainder_x -= *steps_x * per_step;
    } else {
        scroll_remainder_x = 0;
        *steps_y = scroll_remainder_y / per_step;
        scroll_remainder_y -= *steps_y * per_step;
    }
}

/* =========================
 * Pointer speed
 * ========================= */

/* Scale by percent / 100 and keep the fraction for the next read, so slow moves are not cut to 0 */
static int16_t a320_scale_with_carry(int16_t v, int32_t percent, int32_t *remainder) {
    int32_t total = v * percent + *remainder;
    int32_t out = total / 100;

    *remainder = total - out * 100;
    return out;
}

/* Halve and keep the odd count for the next read */
static int16_t a320_halve_with_carry(int16_t v, int16_t *remainder) {
    int32_t total = v + *remainder;
    int32_t out = total / 2;

    *remainder = total - out * 2;
    return out;
}

/* Shift halves the speed, Ctrl doubles it, both together leave it unchanged */
static void a320_apply_speed_keys(int16_t *dx, int16_t *dy) {
    if (slow_key_pressed && !fast_key_pressed) {
        *dx = a320_halve_with_carry(*dx, &slow_remainder_x);
        *dy = a320_halve_with_carry(*dy, &slow_remainder_y);
        return;
    }

    slow_remainder_x = 0;
    slow_remainder_y = 0;

    if (fast_key_pressed && !slow_key_pressed) {
        *dx *= 2;
        *dy *= 2;
    }
}

/* =========================
 * Poll work
 * ========================= */

static void a320_poll_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = CONTAINER_OF(work, struct k_work_delayable, work);
    struct a320_data *data = CONTAINER_OF(dwork, struct a320_data, poll_work);
    int16_t dx = 0, dy = 0;

    int ret = a320_read_motion(data->dev, &dx, &dy);

    touched = ret > 0;

    if (ret > 0) {
        atomic_add(&motion_counts, abs(dx) + abs(dy));
    }

    if (ret > 0 && (dx || dy) && !motion_held) {
        if (current_indicators & HID_INDICATORS_SCROLL_MODE) {
            /* Shift and Ctrl keep their wheel meaning (horizontal scroll, zoom), no speed change */
            int32_t steps_x, steps_y;

            a320_scroll_steps(dx, dy, k_uptime_get(), &steps_x, &steps_y);

            /* Send nothing short of a full step, so empty reports do not fill the BLE queue */
            if (steps_x != 0) {
                input_report_rel(data->dev, INPUT_REL_HWHEEL, steps_x, true, K_FOREVER);
            }
            if (steps_y != 0) {
                input_report_rel(data->dev, INPUT_REL_WHEEL, steps_y, true, K_FOREVER);
            }
        } else {
            /* 1.5 times the sensor movement at 100 % */
            dx = a320_scale_with_carry(dx, CONFIG_A320_TRACKPAD_SPEEDMULTIPLIER_HORIZONTAL * 3 / 2,
                                       &pointer_remainder_x);
            dy = a320_scale_with_carry(dy, CONFIG_A320_TRACKPAD_SPEEDMULTIPLIER_VERTICAL * 3 / 2,
                                       &pointer_remainder_y);
            a320_apply_speed_keys(&dx, &dy);

            if (dx || dy) {
                input_report_rel(data->dev, INPUT_REL_X, dx, false, K_FOREVER);
                input_report_rel(data->dev, INPUT_REL_Y, dy, true, K_FOREVER);
            }
        }
    }

    k_work_reschedule(&data->poll_work, K_MSEC(CONFIG_A320_POLL_INTERVAL_MS));
}

bool tp_is_touched(void) { return touched; }

uint32_t a320_motion_counts(void) { return (uint32_t)atomic_get(&motion_counts); }

void a320_hold_motion(bool hold) { motion_held = hold; }

/* =========================
 * Init
 * ========================= */

static int a320_init(const struct device *dev) {
    const struct a320_dev_config *cfg = dev->config;
    struct a320_data *data = dev->data;

    if (!device_is_ready(cfg->i2c.bus))
        return -ENODEV;

    data->dev = dev;

    k_work_init_delayable(&data->poll_work, a320_poll_work_handler);
    k_work_schedule(&data->poll_work, K_MSEC(CONFIG_A320_POLL_INTERVAL_MS));

    LOG_INF("A320 init OK addr=0x%02X", cfg->i2c.addr);

    return 0;
}

/* =========================
 * Device define
 * ========================= */

#define A320_DEFINE(inst)                                                                          \
    static struct a320_data a320_data_##inst;                                                      \
    static const struct a320_dev_config a320_cfg_##inst = {                                        \
        .i2c = I2C_DT_SPEC_INST_GET(inst),                                                         \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(inst, a320_init, NULL, &a320_data_##inst, &a320_cfg_##inst, POST_KERNEL, \
                          CONFIG_INPUT_A320_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(A320_DEFINE)

ZMK_LISTENER(a320_hid_listener, hid_indicators_listener);
ZMK_SUBSCRIPTION(a320_hid_listener, zmk_hid_indicators_changed);

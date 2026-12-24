/*
 * A320-like optical trackpad driver (I2C, motion pin interrupt, Zephyr input subsystem)
 *
 * The Q20 is built with one of two sensors, at I2C address 0x37 or 0x3B. The driver probes for
 * both; the register sequences and the orientation are those of the factory firmware.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT avago_a320

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>

#include <stdlib.h>
#include <drivers/ext_power.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/hid_indicators_changed.h>

#include "a320.h"
#include "trackpad_level.h"

LOG_MODULE_REGISTER(a320, CONFIG_ZMK_LOG_LEVEL);

/* =========================
 * Configurable parameters
 * ========================= */

/*
 * In mouse mode hold the left aA (Shift) to slow the pointer down and the 0 key (Ctrl) to speed it
 * up, like Windows Mouse Keys. Checked by physical position, as the 0 key types 0 on the symbol
 * layer. Scroll mode is not affected.
 */
#define SLOW_KEY_POSITION 35
#define FAST_KEY_POSITION 36

/* How often the sensor is read while it reports motion */
#define READ_INTERVAL_MS 2

/* How often to look for the sensor or for its power, and for motion the interrupt did not report */
#define CHECK_INTERVAL_MS 250

/* Look for the sensor again after this many failed reads in a row */
#define MAX_READ_ERRORS 16

/*
 * After this long without motion the finger may land anew, and the first reads can jump. Drop them
 * if they are bigger than TOUCH_NOISE_COUNTS; the small steps of a creeping finger pass.
 */
#define TOUCH_GAP_MS 200
#define TOUCH_NOISE_READS 2
#define TOUCH_NOISE_COUNTS 3

/* After the finger stops or lifts for this long, drop the scroll movement short of a full step */
#define SCROLL_IDLE_RESET_MS 200

/* Each swipe first moves this many counts, then locks to horizontal or vertical scrolling */
#define SCROLL_AXIS_LOCK_COUNTS 16

/* =========================
 * HID indicators
 * ========================= */

static zmk_hid_indicators_t current_indicators;
#define HID_INDICATORS_SCROLL_LOCK (1 << 2)
/* Scroll mode follows Scroll Lock only (tap the Call key), not Caps Lock */
#define HID_INDICATORS_SCROLL_MODE HID_INDICATORS_SCROLL_LOCK

/* =========================
 * State
 * ========================= */

static bool slow_key_pressed = false;
static bool fast_key_pressed = false;

static int64_t last_read_ms = 0;
static int noise_reads = 0;

static int32_t scroll_remainder_x = 0;
static int32_t scroll_remainder_y = 0;
static int64_t scroll_last_motion_ms = 0;

enum scroll_axis { SCROLL_AXIS_NONE, SCROLL_AXIS_X, SCROLL_AXIS_Y };
static enum scroll_axis scroll_axis = SCROLL_AXIS_NONE;

/* Raw motion total, read by the trackpad click behavior to tell a click from a swipe */
static atomic_t motion_counts = ATOMIC_INIT(0);

/* Set by the trackpad click behavior during a press: count the motion, send nothing */
static bool motion_held = false;

static int16_t slow_remainder_x = 0;
static int16_t slow_remainder_y = 0;

static int32_t pointer_remainder_x = 0;
static int32_t pointer_remainder_y = 0;

/* An I2C transfer blocks for half a second when the bus hangs, so keep it off the system queue */
static K_THREAD_STACK_DEFINE(a320_stack, 1024);
static struct k_work_q a320_queue;

struct a320_sensor {
    uint16_t addr;
    uint8_t reg;
    /* finger right = +dx, finger down = +dy */
    int (*read)(const struct i2c_dt_spec *i2c, int16_t *dx, int16_t *dy);
};

struct a320_dev_config {
    struct i2c_dt_spec i2c;
    struct gpio_dt_spec motion;
};

struct a320_data {
    const struct device *dev;
    const struct a320_sensor *sensor; /* NULL until one answers */
    int read_errors;
    struct k_work_delayable work;
    struct gpio_callback motion_callback;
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

ZMK_LISTENER(a320_hid_listener, hid_indicators_listener);
ZMK_SUBSCRIPTION(a320_hid_listener, zmk_hid_indicators_changed);

/* =========================
 * Sensors
 * ========================= */

static int a320_read_37(const struct i2c_dt_spec *i2c, int16_t *dx, int16_t *dy) {
    uint8_t reg = 0x0A;
    uint8_t buf[7];

    /* This sensor gets the register address twice before the read */
    if (i2c_write_dt(i2c, &reg, 1) < 0 || i2c_write_dt(i2c, &reg, 1) < 0 ||
        i2c_burst_read_dt(i2c, reg, buf, sizeof(buf)) < 0)
        return -EIO;

    *dx = (int8_t)buf[1];
    *dy = -(int8_t)buf[3];
    return 0;
}

static int a320_read_3b(const struct i2c_dt_spec *i2c, int16_t *dx, int16_t *dy) {
    uint8_t reg = 0x82;
    uint8_t buf[3];

    if (i2c_write_dt(i2c, &reg, 1) < 0 || i2c_burst_read_dt(i2c, reg, buf, sizeof(buf)) < 0)
        return -EIO;

    *dx = (int8_t)buf[2];
    *dy = (int8_t)buf[1];
    return 0;
}

static const struct a320_sensor sensors[] = {
    {.addr = 0x37, .reg = 0x0A, .read = a320_read_37},
    {.addr = 0x3B, .reg = 0x82, .read = a320_read_3b},
};

/* The sensor that answers a write of its register address, or else a read */
static const struct a320_sensor *a320_probe(const struct device *bus) {
    for (int i = 0; i < ARRAY_SIZE(sensors); i++) {
        uint8_t reg = sensors[i].reg;

        if (i2c_write(bus, &reg, 1, sensors[i].addr) == 0)
            return &sensors[i];
    }

    for (int i = 0; i < ARRAY_SIZE(sensors); i++) {
        uint8_t byte;

        if (i2c_read(bus, &byte, 1, sensors[i].addr) == 0)
            return &sensors[i];
    }

    return NULL;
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
 * Motion
 * ========================= */

static void a320_report_motion(const struct device *dev, int16_t dx, int16_t dy) {
    int64_t now = k_uptime_get();

    if (now - last_read_ms > TOUCH_GAP_MS) {
        noise_reads = TOUCH_NOISE_READS;
    }
    last_read_ms = now;

    if (!dx && !dy) {
        return;
    }
    if (noise_reads > 0) {
        noise_reads--;
        if (abs(dx) + abs(dy) > TOUCH_NOISE_COUNTS) {
            return;
        }
    }

    atomic_add(&motion_counts, abs(dx) + abs(dy));

    if (motion_held) {
        return;
    }

    if (current_indicators & HID_INDICATORS_SCROLL_MODE) {
        /* Shift and Ctrl keep their wheel meaning (horizontal scroll, zoom), no speed change */
        int32_t steps_x, steps_y;

        a320_scroll_steps(dx, dy, now, &steps_x, &steps_y);

        /* Send nothing short of a full step, so empty reports do not fill the BLE queue */
        if (steps_x != 0) {
            input_report_rel(dev, INPUT_REL_HWHEEL, steps_x, true, K_FOREVER);
        }
        if (steps_y != 0) {
            input_report_rel(dev, INPUT_REL_WHEEL, steps_y, true, K_FOREVER);
        }
        return;
    }

    /* 0.75 to 2.1 times the sensor movement, the same scale as in the factory firmware */
    int32_t percent = (40 + trackpad_level_get()) * 3 / 2;

    dx = a320_scale_with_carry(dx, percent, &pointer_remainder_x);
    dy = a320_scale_with_carry(dy, percent, &pointer_remainder_y);
    a320_apply_speed_keys(&dx, &dy);

    if (dx || dy) {
        input_report_rel(dev, INPUT_REL_X, dx, false, K_FOREVER);
        input_report_rel(dev, INPUT_REL_Y, dy, true, K_FOREVER);
    }
}

/* The trackpad on/off key switches EXT_POWER */
static bool a320_powered(void) {
#if IS_ENABLED(CONFIG_ZMK_EXT_POWER)
    return ext_power_get(DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic))) != 0;
#else
    return true;
#endif
}

static void a320_read(const struct device *dev) {
    const struct a320_dev_config *cfg = dev->config;
    struct a320_data *data = dev->data;
    struct i2c_dt_spec i2c = {.bus = cfg->i2c.bus, .addr = data->sensor->addr};
    int16_t dx = 0, dy = 0;

    if (data->sensor->read(&i2c, &dx, &dy) < 0) {
        if (++data->read_errors >= MAX_READ_ERRORS) {
            LOG_WRN("A320 stopped answering");
            data->sensor = NULL;
        }
        return;
    }

    data->read_errors = 0;
    a320_report_motion(dev, dx, dy);
}

static void a320_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct a320_data *data = CONTAINER_OF(dwork, struct a320_data, work);
    const struct a320_dev_config *cfg = data->dev->config;

    if (!a320_powered()) {
        data->sensor = NULL;
    } else if (!data->sensor) {
        data->sensor = a320_probe(cfg->i2c.bus);
        data->read_errors = 0;
        if (data->sensor) {
            LOG_INF("A320 found at 0x%02X", data->sensor->addr);
        }
    }

    if (data->sensor && gpio_pin_get_dt(&cfg->motion) > 0) {
        a320_read(data->dev);
        k_work_reschedule_for_queue(&a320_queue, &data->work, K_MSEC(READ_INTERVAL_MS));
        return;
    }

    k_work_reschedule_for_queue(&a320_queue, &data->work, K_MSEC(CHECK_INTERVAL_MS));

    /* Last, so that motion from here on overrides the delay */
    if (data->sensor) {
        gpio_pin_interrupt_configure_dt(&cfg->motion, GPIO_INT_LEVEL_ACTIVE);
    }
}

static void a320_motion_handler(const struct device *port, struct gpio_callback *cb,
                                gpio_port_pins_t pins) {
    struct a320_data *data = CONTAINER_OF(cb, struct a320_data, motion_callback);
    const struct a320_dev_config *cfg = data->dev->config;

    /* The work handler turns it on again when there is nothing left to read */
    gpio_pin_interrupt_configure_dt(&cfg->motion, GPIO_INT_DISABLE);
    k_work_reschedule_for_queue(&a320_queue, &data->work, K_NO_WAIT);
}

uint32_t a320_motion_counts(void) { return (uint32_t)atomic_get(&motion_counts); }

void a320_hold_motion(bool hold) { motion_held = hold; }

/* =========================
 * Init
 * ========================= */

static int a320_init(const struct device *dev) {
    const struct a320_dev_config *cfg = dev->config;
    struct a320_data *data = dev->data;
    int err;

    if (!device_is_ready(cfg->i2c.bus) || !gpio_is_ready_dt(&cfg->motion))
        return -ENODEV;

    data->dev = dev;

    err = gpio_pin_configure_dt(&cfg->motion, GPIO_INPUT);
    if (err < 0)
        return err;

    gpio_init_callback(&data->motion_callback, a320_motion_handler, BIT(cfg->motion.pin));
    err = gpio_add_callback(cfg->motion.port, &data->motion_callback);
    if (err < 0)
        return err;

    static const struct k_work_queue_config queue_config = {.name = "a320"};

    k_work_queue_start(&a320_queue, a320_stack, K_THREAD_STACK_SIZEOF(a320_stack),
                       K_PRIO_PREEMPT(10), &queue_config);
    k_work_init_delayable(&data->work, a320_work_handler);
    k_work_schedule_for_queue(&a320_queue, &data->work, K_MSEC(10));

    return 0;
}

/* =========================
 * Device define
 * ========================= */

#define A320_DEFINE(inst)                                                                          \
    static struct a320_data a320_data_##inst;                                                      \
    static const struct a320_dev_config a320_cfg_##inst = {                                        \
        .i2c = I2C_DT_SPEC_INST_GET(inst),                                                         \
        .motion = GPIO_DT_SPEC_INST_GET(inst, motion_gpios),                                       \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(inst, a320_init, NULL, &a320_data_##inst, &a320_cfg_##inst, POST_KERNEL, \
                          CONFIG_INPUT_A320_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(A320_DEFINE)

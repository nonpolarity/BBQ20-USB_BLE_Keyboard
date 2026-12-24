/*
 * Trackpad level (10-100), saved to flash: it sets the pointer speed and the brightness of the
 * trackpad LED. The behavior steps it down (parameter 0) or up (parameter 1).
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_trackpad_level

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include "trackpad_led.h"
#include "trackpad_level.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LEVEL_MIN 10
#define LEVEL_MAX 100
#define LEVEL_STEP 10

static uint8_t level = CONFIG_TRACKPAD_LEVEL_START;

uint8_t trackpad_level_get(void) { return level; }

#if IS_ENABLED(CONFIG_SETTINGS)

static int trackpad_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                 void *cb_arg) {
    const char *next;
    uint8_t saved;

    if (!settings_name_steq(name, "level", &next) || next) {
        return -ENOENT;
    }
    if (len != sizeof(saved)) {
        return -EINVAL;
    }

    int rc = read_cb(cb_arg, &saved, sizeof(saved));
    if (rc < 0) {
        return rc;
    }
    level = CLAMP(saved, LEVEL_MIN, LEVEL_MAX);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(trackpad, "trackpad", NULL, trackpad_settings_set, NULL, NULL);

#endif

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define LEVEL_DOWN 0
#define LEVEL_UP 1

#if IS_ENABLED(CONFIG_SETTINGS)

static void save_work_handler(struct k_work *work) {
    settings_save_one("trackpad/level", &level, sizeof(level));
}

static K_WORK_DELAYABLE_DEFINE(save_work, save_work_handler);

#endif

static int on_trackpad_level_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    int step = binding->param1 == LEVEL_UP ? LEVEL_STEP : -LEVEL_STEP;

    level = CLAMP(level + step, LEVEL_MIN, LEVEL_MAX);
    LOG_DBG("trackpad level %d", level);
    trackpad_led_show_level();

#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_reschedule(&save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
#endif
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_trackpad_level_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_parameter_value_metadata param_values[] = {
    {
        .display_name = "Down",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LEVEL_DOWN,
    },
    {
        .display_name = "Up",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LEVEL_UP,
    },
};

static const struct behavior_parameter_metadata_set param_set = {
    .param1_values = param_values,
    .param1_values_len = ARRAY_SIZE(param_values),
};

static const struct behavior_parameter_metadata metadata = {
    .sets_len = 1,
    .sets = &param_set,
};

#endif

static const struct behavior_driver_api behavior_trackpad_level_driver_api = {
    .binding_pressed = on_trackpad_level_pressed,
    .binding_released = on_trackpad_level_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_trackpad_level_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */

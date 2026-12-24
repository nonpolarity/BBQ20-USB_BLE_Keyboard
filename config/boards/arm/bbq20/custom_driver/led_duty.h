/*
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>
#include <zephyr/sys/util.h>

/*
 * Brightness (0-100) to PWM duty, squared so the low steps are dimmer and closer to how the eye
 * sees it: 10 -> 1%, 20 -> 4%, 50 -> 25%, 100 -> 100%. A non-zero brightness stays at least 1%.
 */
static inline uint8_t led_duty(uint8_t level) {
    if (level == 0) {
        return 0;
    }
    return MAX(1, (level * level + 50) / 100);
}

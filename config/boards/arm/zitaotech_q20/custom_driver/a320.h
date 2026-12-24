/*
 * Copyright (c) 2023 ZitaoTech
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef A320_H
#define A320_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Total trackpad motion (|dx| + |dy| in sensor counts) since boot, wrapping on overflow.
 *
 * Compare two readings with unsigned subtraction to get the motion in between.
 */
uint32_t a320_motion_counts(void);

/**
 * @brief Hold back trackpad motion, so the pointer and the wheel stay put.
 *
 * a320_motion_counts() keeps counting. The motion held back is dropped, not sent later.
 */
void a320_hold_motion(bool hold);

#endif // A320_H

/*
 * Ways into the UF2 bootloader that do not depend on the keymap.
 *
 * - Hold the trackpad down while the keyboard powers on, like with the factory firmware. This is
 *   checked before the kernel, USB and Bluetooth start, so it also leads back to the bootloader
 *   from a firmware that does not work otherwise.
 * - The settings_reset firmware has no working keys. It restarts in the bootloader by itself once
 *   the settings are erased, ready for the next firmware file.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>

#include <dt-bindings/zmk/matrix_transform.h>
#include <dt-bindings/zmk/reset.h>

#define BOOT_KEY_POSITION 2
#define BOOT_KEY_RC DT_PROP_BY_IDX(DT_NODELABEL(default_transform), map, BOOT_KEY_POSITION)

#define KSCAN_NODE DT_NODELABEL(kscan0)

static const struct gpio_dt_spec rows[] = {
    DT_FOREACH_PROP_ELEM_SEP(KSCAN_NODE, row_gpios, GPIO_DT_SPEC_GET_BY_IDX, (, ))};
static const struct gpio_dt_spec cols[] = {
    DT_FOREACH_PROP_ELEM_SEP(KSCAN_NODE, col_gpios, GPIO_DT_SPEC_GET_BY_IDX, (, ))};

static int boot_key_init(void) {
    const struct gpio_dt_spec *row = &rows[KT_ROW(BOOT_KEY_RC)];
    const struct gpio_dt_spec *col = &cols[KT_COL(BOOT_KEY_RC)];

    /* A key press that woke the keyboard from deep sleep is not meant for the bootloader */
    if (nrf_power_resetreas_get(NRF_POWER) & NRF_POWER_RESETREAS_OFF_MASK) {
        return 0;
    }

    gpio_pin_configure_dt(row, GPIO_INPUT);
    gpio_pin_configure_dt(col, GPIO_OUTPUT_ACTIVE);
    k_busy_wait(100);

    bool held = gpio_pin_get_dt(row) > 0;

    gpio_pin_configure(col->port, col->pin, GPIO_DISCONNECTED);

    if (held) {
        sys_reboot(RST_UF2);
    }
    return 0;
}

/* Right after the GPIO driver, and before the kernel waits for the low frequency clock */
SYS_INIT(boot_key_init, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE);

#if IS_ENABLED(CONFIG_ZMK_SETTINGS_RESET_ON_START)

static int settings_reset_done(void) {
    sys_reboot(RST_UF2);
    return 0;
}

/* The settings are erased in POST_KERNEL */
SYS_INIT(settings_reset_done, APPLICATION, 0);

#endif

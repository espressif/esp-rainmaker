/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Board-specific bring-up for M5Stack Tab5 (ESP32-P4 host + ESP32-C6 over
 * esp-hosted SDIO). This is the only file with Tab5-specific code; the rest
 * of the example is board-agnostic and can be retargeted by swapping this
 * directory for another `main/<board>/` sibling.
 */

#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Bring up Tab5 hardware: i2c, IO expander, codec, GT911 reset
 *        sequence, LCD via the m5stack_tab5 BSP, LVGL, brightness and
 *        rotation. After this returns, LVGL is up and display backlight
 *        is on at the user's saved brightness.
 */
esp_err_t board_init(void);

/**
 * @brief Replace LVGL's default indev read_cb with a rotation-aware reader
 *        and install a small on-screen overlay (LCD canvas resolution; tap
 *        coords + read counter when touched). Call after the first UI
 *        screen has been shown so the overlay lands on lv_layer_top.
 */
esp_err_t board_install_touch_fix(void);

/**
 * @brief Complete board-level hosted BT setup. With the Tab5 factory C6
 *        firmware and esp-hosted 2.x, the INIT event already installs the
 *        NimBLE VHCI transport, so no extra FeatureControl RPC is required.
 */
esp_err_t board_hosted_bt_init(void);

#ifdef __cplusplus
}
#endif

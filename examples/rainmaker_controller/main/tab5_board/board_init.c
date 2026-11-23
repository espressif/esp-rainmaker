/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* M5Stack Tab5 (ESP32-P4 + ESP32-C6) board bring-up.
 *
 * Tab5 specifics encoded here (each cost real debug time during bring-up):
 *
 * 1. GT911 capacitive touch needs a proper reset sequence with INT held
 *    high to select the backup I2C address (0x14) and enter scan mode.
 *    The BSP's bsp_reset_tp() is what works; we run it twice with a
 *    settle gap because the on-board reset button briefly power-cycles
 *    peripherals in a way that lets GT911's flash->RAM config copy abort.
 *
 * 2. After bsp_reset_tp(), the chip can come up in a state where its
 *    command register 0x8040 still selects sleep/test mode. We open a
 *    direct I2C handle and force coord-status mode + issue a soft reset
 *    + baseline update before letting LVGL's indev driver poll it.
 *
 * 3. GPIO drive-strength: Tab5's high-traffic pins (touch INT, audio,
 *    SYS-I2C, SD card) need GPIO_DRIVE_CAP_0 to keep EMI down so GT911
 *    doesn't get stuck in noise-rejection. Pins 8-13 + 15 are the SDIO
 *    bus to the C6 — leave at default drive (40 MHz SDIO needs it).
 *
 * 4. Hosted BT: the Tab5 factory C6 firmware uses the legacy v2 hosted
 *    protocol. esp-hosted 2.x installs its NimBLE VHCI binding while handling
 *    the INIT event; sending the newer FeatureControl RPC is unsupported.
 *
 * 5. The touch-status overlay (rotation-aware indev callback + tiny LVGL
 *    label on lv_layer_top) replaces the BSP's default read_cb. Idle text
 *    shows the LVGL canvas resolution; press text shows raw + transformed
 *    coords plus the indev read count. Useful when UART isn't routed.
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <bsp/m5stack_tab5.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_lcd_touch.h>
#include <esp_log.h>
#include <lvgl.h>

#include "board_init.h"
#include "ui/app_brightness.h"
#include "ui/display_rotation.h"

/* Defined in m5stack_tab5.c but not exposed in the public BSP header. */
extern esp_lcd_touch_handle_t bsp_display_get_touch_handle(void);

static const char *TAG = "board_tab5";

/* GT911 INT pin (used for backup-address selection during reset). */
#define GT911_INT_GPIO  GPIO_NUM_23

/* On-screen touch status overlay (UART isn't routed out on this board).
 * Idle text shows GT911 product ID and config summary, e.g.
 * "911 v50 720x1280 t10" — useful as a glance health check: anything
 * other than "911 v50 720x1280 t10" (e.g. "911 v00 0x0 t0", "noh", "err")
 * means the chip didn't come up cleanly and touch won't work. Press text
 * shows raw + transformed coords plus the indev read count:
 * "p(x,y) l(x,y) #N". */
static lv_obj_t                *s_touch_status = NULL;
static volatile uint32_t        s_read_count   = 0;
static char                     s_status_buf[96];
static i2c_master_dev_handle_t  s_gt911_dev    = NULL;
static char                     s_pid[8]       = "?";    /* GT911 product ID at 0x8140 */
static char                     s_cfg_summary[40] = "?"; /* "v50 720x1280 t10" or similar */

/* ---- GT911 direct I2C helpers ----------------------------------------- */

/* Read GT911 status register 0x814E. Returns the raw byte, or 0xFE on i2c
 * failure / 0xFD if our direct device handle wasn't created. */
__attribute__((unused))
static uint8_t gt911_read_status(void)
{
    if (!s_gt911_dev) return 0xFD;
    uint8_t reg[2] = {0x81, 0x4E};
    uint8_t status = 0xFF;
    if (i2c_master_transmit_receive(s_gt911_dev, reg, 2, &status, 1, 50) != ESP_OK) {
        return 0xFE;
    }
    return status;
}

/* Kick GT911 into scan mode by writing 0x02 (soft reset / reload config) to
 * the command register 0x8040. Some GT911 units come up out of TP_RST in a
 * non-scanning state; this command forces them to reload their internal
 * config flash and resume scanning. */
static esp_err_t gt911_soft_reset(void)
{
    if (!s_gt911_dev) return ESP_FAIL;
    uint8_t buf[3] = {0x80, 0x40, 0x02};
    return i2c_master_transmit(s_gt911_dev, buf, 3, 100);
}

/* Force command register back to 0x00 (coord status mode = "operational").
 * If a previous firmware left the chip in screen-off/sleep/test mode and
 * neither HW nor soft reset cleared it, this explicit write should. */
static esp_err_t gt911_set_coord_mode(void)
{
    if (!s_gt911_dev) return ESP_FAIL;
    uint8_t buf[3] = {0x80, 0x40, 0x00};
    return i2c_master_transmit(s_gt911_dev, buf, 3, 100);
}

/* Read 4-byte product ID at 0x8140. A real GT911 returns ASCII "911\0".
 * Anything else means we're talking to a different chip (or i2c is broken). */
static void gt911_read_product_id(char out[5])
{
    if (!s_gt911_dev) { out[0] = 'n'; out[1] = 'o'; out[2] = 'h'; out[3] = '\0'; return; }
    uint8_t reg[2] = {0x81, 0x40};
    uint8_t pid[4] = {0};
    if (i2c_master_transmit_receive(s_gt911_dev, reg, 2, pid, 4, 50) != ESP_OK) {
        out[0] = 'e'; out[1] = 'r'; out[2] = 'r'; out[3] = '\0';
        return;
    }
    for (int i = 0; i < 3; i++) {
        out[i] = (pid[i] >= 0x20 && pid[i] < 0x7F) ? (char)pid[i] : '?';
    }
    out[3] = '\0';
}

/* Read first 6 bytes of the GT911 config table starting at 0x8047 and
 * summarise them: config version + X resolution + Y resolution + touch
 * count. Lets us tell at a glance whether the chip's RAM config is sane.
 *   Layout (little-endian where 16-bit):
 *     0x8047 : config version
 *     0x8048-0x8049 : X resolution
 *     0x804A-0x804B : Y resolution
 *     0x804C : module switch (low nibble = max touch points) */
static void gt911_read_cfg_summary(char *out, size_t out_len)
{
    if (!s_gt911_dev) { snprintf(out, out_len, "noh"); return; }
    uint8_t reg[2] = {0x80, 0x47};
    uint8_t cfg[6] = {0};
    if (i2c_master_transmit_receive(s_gt911_dev, reg, 2, cfg, 6, 50) != ESP_OK) {
        snprintf(out, out_len, "err");
        return;
    }
    uint16_t xres = (uint16_t)cfg[1] | ((uint16_t)cfg[2] << 8);
    uint16_t yres = (uint16_t)cfg[3] | ((uint16_t)cfg[4] << 8);
    uint8_t  ntouch = cfg[5] & 0x0F;
    snprintf(out, out_len, "v%02X %ux%u t%u",
             (unsigned)cfg[0], (unsigned)xres, (unsigned)yres, (unsigned)ntouch);
}

/* "Baseline update" command (0x03) — forces GT911 to recompute its capacitive
 * baseline from the current sensor state. Cheap to try; sometimes nudges a
 * stuck chip into normal scanning. */
static esp_err_t gt911_baseline_update(void)
{
    if (!s_gt911_dev) return ESP_FAIL;
    uint8_t buf[3] = {0x80, 0x40, 0x03};
    return i2c_master_transmit(s_gt911_dev, buf, 3, 100);
}

/* ---- Rotation-aware LVGL indev read callback -------------------------- */

/* Coord plumbing on this combo (LVGL 9.2.2 + esp_lvgl_port 2.5.0 + sw_rotate
 * + LV_DISPLAY_ROTATION_90):
 *   - LVGL's logical canvas stays at panel native 1280x720 (esp_lvgl_port
 *     rotates at flush time, doesn't touch LVGL's hor/ver_res).
 *   - GT911 reports panel-native landscape coords *despite* its config table
 *     listing the resolution as 720x1280: pt.x in [0..1279], pt.y in [0..719]
 *     (likely an internal swap_xy bit in the config, but empirically that's
 *     the range the chip delivers).
 *   - Both already match LVGL's 1280x720 canvas, so the transform is the
 *     identity. If taps land mirrored on one or both axes after a flash,
 *     flip the corresponding axis using BSP_LCD_H_RES / V_RES.
 *
 * We deliberately do NOT poke GT911 register 0x814E from this callback. The
 * BSP's esp_lcd_touch driver reads 0x814E and writes 0 back to ack the touch
 * buffer; an extra direct read can interleave with that cycle and leave the
 * chip reporting stale or stuck "buffer ready" status. */
static void touch_read_rotated(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    s_read_count++;

    esp_lcd_touch_handle_t tp = bsp_display_get_touch_handle();
    if (tp == NULL) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    esp_lcd_touch_point_data_t pt[1] = {0};
    uint8_t cnt = 0;
    esp_lcd_touch_read_data(tp);
    esp_err_t err = esp_lcd_touch_get_data(tp, pt, &cnt, 1);

    if (err == ESP_OK && cnt > 0) {
        uint16_t px = pt[0].x, py = pt[0].y;
        /* GT911 reports panel-native portrait coords (px in [0..719],
         * py in [0..1279]). LVGL's indev_pointer_proc applies the
         * rotation transform itself based on disp->rotation, mapping
         * these into the rotated landscape canvas — so we just pass
         * identity here, both at 90° and 270°. Earlier attempts to
         * pre-flip in this callback double-transformed and produced
         * negative coords. */
        uint16_t lx = px;
        uint16_t ly = py;

        data->point.x = lx;
        data->point.y = ly;
        data->state   = LV_INDEV_STATE_PRESSED;

        if (s_touch_status) {
            snprintf(s_status_buf, sizeof(s_status_buf),
                     "p(%u,%u) l(%u,%u) #%lu",
                     (unsigned)px, (unsigned)py,
                     (unsigned)lx, (unsigned)ly,
                     (unsigned long)s_read_count);
            lv_label_set_text(s_touch_status, s_status_buf);
        }
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
        if (s_touch_status && (s_read_count % 20 == 0)) {
            snprintf(s_status_buf, sizeof(s_status_buf), "%s %s",
                     s_pid, s_cfg_summary);
            lv_label_set_text(s_touch_status, s_status_buf);
        }
    }
}

/* ---- Public API ------------------------------------------------------- */

esp_err_t board_init(void)
{
    /* Match upstream Tab5 UserDemo's init order exactly. The camera 24 MHz
     * LEDC clock comes first — empirically harmless to touch, but the
     * bisection rule is "match the working configuration". */
    bsp_cam_osc_init();

    bsp_i2c_init();
    bsp_io_expander_pi4ioe_init(bsp_i2c_get_handle());

    /* Match upstream UserDemo's init order. Without this, GT911 doesn't get
     * enough time / current to finish its internal boot before bsp_reset_tp,
     * and silently fails to report touches. */
    bsp_set_charge_qc_en(true);
    vTaskDelay(pdMS_TO_TICKS(50));
    bsp_set_charge_en(true);

    bsp_i2c_scan();             /* pings every i2c device, incl. GT911 @ 0x14 */
    bsp_codec_init();           /* additional ~100 ms of i2c chatter */

    vTaskDelay(pdMS_TO_TICKS(200));   /* power rails settle */
    /* Use the BSP's own touch reset (matches Tab5 UserDemo, which works).
     * bsp_reset_tp() does: gpio_reset_pin(GPIO 23) -> input (board pull-up
     * holds INT high, selecting GT911 backup addr 0x14), then 100 ms RST low
     * via PI4IOE P4/P5 + 100 ms RST high. Total >=200 ms post-RST settle.
     *
     * Run it TWICE with a settle gap between. On cold boot once is enough,
     * but the on-board reset button briefly power-cycles peripherals in a
     * way that sometimes lets GT911's flash->RAM config copy abort before
     * it finishes. A second pass gives the chip another clean RST edge from
     * a quiet line and the load completes. USB-JTAG (idf.py monitor) reset
     * doesn't hit this path because it doesn't power-cycle GT911 at all. */
    bsp_reset_tp();
    vTaskDelay(pdMS_TO_TICKS(200));
    bsp_reset_tp();

    lvgl_port_cfg_t lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_port_cfg.task_priority = 5;
    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = lvgl_port_cfg,
        .buffer_size   = BSP_LCD_H_RES * BSP_LCD_V_RES,
        .double_buffer = true,
        .flags = {
            .buff_dma    = true,
            .buff_spiram = true,
            .sw_rotate   = true,
        },
    };
    lv_display_t *disp = bsp_display_start_with_config(&cfg);
    if (!disp) {
        ESP_LOGE(TAG, "bsp_display_start_with_config failed");
        return ESP_FAIL;
    }
    /* Rotation comes from NVS (default 90° if unset). User can toggle
     * between 90° and 270° via the status-bar button at runtime. */
    display_rotation_init(disp);
    bsp_display_backlight_on();
    /* bsp_display_backlight_on() sets duty to 100% linear; immediately
     * override with the user's saved (γ-corrected) brightness from NVS. */
    app_brightness_init();

    /* Weaken drive capability on Tab5's high-traffic GPIOs (matches upstream
     * UserDemo's set_gpio_output_capability). The default strong drive on
     * these pins — especially GPIO 23 (touch INT) and 22 (backlight LEDC) —
     * creates enough EMI to keep the GT911's touch-sensing front-end stuck
     * in noise-rejection / no-scan mode. Cap-0 fixes that. */
    static const gpio_num_t weaken[] = {
        GPIO_NUM_0, GPIO_NUM_1,                                         /* EXT I2C */
        /* GPIO_NUM_8..13 + GPIO_NUM_15 are the esp-hosted SDIO bus to the C6
         * (CLK=12, CMD=13, D0=11, D1=10, D2=9, D3=8, RST=15) — running at
         * 40 MHz needs default (or stronger) drive. Weakening them to CAP_0
         * makes sdmmc_init_ocr time out (send_op_cond -> 0x107). Leave at
         * default drive.
         * GPIO_NUM_22 intentionally NOT weakened — it's the backlight LEDC
         * PWM pin; weakening it severs LEDC from the GPIO and
         * bsp_display_brightness_set stops working visually. */
        GPIO_NUM_23,                                                    /* touch INT */
        GPIO_NUM_26, GPIO_NUM_27, GPIO_NUM_28, GPIO_NUM_29, GPIO_NUM_30,/* Audio */
        GPIO_NUM_31, GPIO_NUM_32,                                       /* SYS I2C */
        GPIO_NUM_39, GPIO_NUM_40, GPIO_NUM_41, GPIO_NUM_42, GPIO_NUM_43, GPIO_NUM_44, /* SD */
    };
    for (size_t i = 0; i < sizeof(weaken) / sizeof(weaken[0]); i++) {
        gpio_set_drive_capability(weaken[i], GPIO_DRIVE_CAP_0);
    }
    return ESP_OK;
}

esp_err_t board_install_touch_fix(void)
{
    /* Open a direct i2c handle to the GT911 (separate from the BSP's
     * panel_io path) so we can read the status register and issue a
     * soft-reset command independent of the esp_lcd_touch driver. */
    i2c_device_config_t gt_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = 0x14,           /* GT911 backup address (matches BSP) */
        .scl_speed_hz    = 400000,
    };
    if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &gt_cfg, &s_gt911_dev) != ESP_OK) {
        ESP_LOGE(TAG, "failed to open direct i2c handle to GT911");
        s_gt911_dev = NULL;
    } else {
        /* Try every escalation we have to wake the chip up, then capture
         * identity + first config byte for the on-screen banner. */
        if (gt911_soft_reset() == ESP_OK) {
            ESP_LOGI(TAG, "GT911 soft-reset (0x02 -> 0x8040) issued");
            vTaskDelay(pdMS_TO_TICKS(50));
        } else {
            ESP_LOGW(TAG, "GT911 soft-reset write failed");
        }
        if (gt911_set_coord_mode() == ESP_OK) {
            ESP_LOGI(TAG, "GT911 coord-status mode (0x00 -> 0x8040) forced");
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (gt911_baseline_update() == ESP_OK) {
            ESP_LOGI(TAG, "GT911 baseline update (0x03 -> 0x8040) issued");
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        gt911_read_product_id(s_pid);
        gt911_read_cfg_summary(s_cfg_summary, sizeof(s_cfg_summary));
        ESP_LOGI(TAG, "GT911 PID='%s' cfg=%s", s_pid, s_cfg_summary);
    }

    bsp_display_lock(0);

    lv_indev_t *indev = bsp_display_get_input_dev();
    if (indev) {
        lv_indev_set_read_cb(indev, touch_read_rotated);
        ESP_LOGI(TAG, "indev read_cb replaced with rotated variant");
    } else {
        ESP_LOGE(TAG, "bsp_display_get_input_dev() == NULL — fix NOT installed");
    }

    bsp_display_unlock();
    return ESP_OK;
}

esp_err_t board_hosted_bt_init(void)
{
    /* esp-hosted 2.x has already installed the VHCI transport during INIT. */
    return ESP_OK;
}

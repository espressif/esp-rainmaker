/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* ESP RainMaker Controller: CLI + optional M5Tab5 LVGL UI. */

#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <nvs_flash.h>
#include "sdkconfig.h"

#if CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY && !CONFIG_SPIRAM_XIP_FROM_PSRAM
#error "PSRAM task stacks do NVS writes; this needs CONFIG_SPIRAM_XIP_FROM_PSRAM"
#endif

#include <esp_rmaker_core.h>
#include <esp_rmaker_standard_params.h>
#include <esp_rmaker_standard_types.h>
#include <esp_rmaker_schedule.h>
#include <esp_rmaker_scenes.h>
#include <esp_rmaker_controller.h>
#include <esp_rmaker_auth_service.h>
#include <esp_rmaker_ota.h>
#include <app_network.h>
#include <app_insights.h>

#include "app_priv.h"
#include "app_node_ctrl.h"
#include "app_user_api_ready.h"
#if CONFIG_EXAMPLE_RM_CLI_ENABLE
#include "app_cli.h"
#endif

#if CONFIG_EXAMPLE_RM_UI_ENABLE
#include <bsp/m5stack_tab5.h>
#include <lvgl.h>
#include <esp_rmaker_ota.h>
#include <esp_rmaker_common_events.h>
#include <esp_rmaker_console.h>
#include <esp_rmaker_common_console.h>

#include "audio_chime.h"
#include "tab5_board/board_init.h"
#include "rmaker_data.h"
#include "ui/device_style.h"
#include "ui/prov_panel.h"
#include "ui/scene_style.h"
#include "ui/screen_idle.h"
#include "ui/screenshot.h"
#include "ui/tile_size.h"
#include "ui/ui.h"
#include "ui/ui_prefetch.h"
#include "user_profile.h"
#if CONFIG_EXAMPLE_RM_PROVISION_ENABLE
#include "ui/provision_host_ui.h"
#endif
#endif

static const char *TAG = "app_main";

#if CONFIG_EXAMPLE_RM_UI_ENABLE
static rmaker_data_change_cb_t s_lvgl_cb = NULL;
static void *s_lvgl_userdata = NULL;

static void lvgl_async_dispatch(void *unused)
{
    (void)unused;
    if (s_lvgl_cb) {
        s_lvgl_cb(s_lvgl_userdata);
    }
}

static void lvgl_marshaller(rmaker_data_change_cb_t cb, void *user_data)
{
    s_lvgl_cb = cb;
    s_lvgl_userdata = user_data;
    bsp_display_lock(0);
    lv_async_call(lvgl_async_dispatch, NULL);
    bsp_display_unlock();
}

static void controller_name_async_refresh(void *unused)
{
    (void)unused;
    ui_refresh_controller_name();
}

static esp_err_t controller_device_write_cb(const esp_rmaker_device_t *device,
                                            const esp_rmaker_param_t *param,
                                            const esp_rmaker_param_val_t val,
                                            void *priv_data,
                                            esp_rmaker_write_ctx_t *ctx)
{
    (void)device;
    (void)priv_data;
    (void)ctx;
    esp_rmaker_param_update_and_report(param, val);

    const char *name = esp_rmaker_param_get_name(param);
    if (name && strcmp(name, ESP_RMAKER_DEF_NAME_PARAM) == 0) {
        bsp_display_lock(0);
        lv_async_call(controller_name_async_refresh, NULL);
        bsp_display_unlock();
    }
    return ESP_OK;
}
#endif

static esp_err_t controller_cb(const char *node_id, const char *data, size_t data_size, void *priv_data)
{
    (void)priv_data;
#if CONFIG_EXAMPLE_RM_UI_ENABLE
    ESP_LOGD(TAG, "mqtt push node=%s len=%u", node_id, (unsigned)data_size);
    rmaker_data_apply_mqtt_update(node_id, data, data_size);
#else
    (void)data;
    ESP_LOGD(TAG, "Controller received data from node %s (%u bytes)", node_id, (unsigned)data_size);
#endif
    return ESP_OK;
}

static void rainmaker_agent_start(void)
{
    esp_rmaker_config_t rainmaker_cfg = {
        .enable_time_sync = false,
    };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&rainmaker_cfg, "ESP RainMaker Controller", "Controller");
    if (!node) {
        ESP_LOGE(TAG, "Could not initialise node. Aborting!!!");
        vTaskDelay(5000 / portTICK_PERIOD_MS);
        abort();
    }

    if (strlen(CONFIG_EXAMPLE_README_URL) > 0) {
        esp_rmaker_node_add_readme(node, CONFIG_EXAMPLE_README_URL);
    }

    esp_rmaker_device_t *controller_device = esp_rmaker_device_create("RMController", "esp.device.controller", NULL);
    esp_rmaker_device_add_param(controller_device, esp_rmaker_name_param_create(ESP_RMAKER_DEF_NAME_PARAM, "ESP-RM-Controller"));
#if CONFIG_EXAMPLE_RM_UI_ENABLE
    esp_rmaker_device_add_cb(controller_device, controller_device_write_cb, NULL);
#endif
    esp_rmaker_node_add_device(node, controller_device);

    esp_rmaker_controller_config_t controller_config = {
        .report_node_details = false,
        .cb = controller_cb,
        .priv_data = NULL,
    };
    esp_rmaker_controller_enable(&controller_config);
    esp_rmaker_auth_service_enable();
    esp_rmaker_ota_enable_default();
    esp_rmaker_timezone_service_enable();
    esp_rmaker_schedule_enable();
    esp_rmaker_scenes_enable();

    esp_rmaker_system_serv_config_t system_serv_config = {
        .flags = SYSTEM_SERV_FLAGS_ALL,
        .reboot_seconds = 2,
        .reset_seconds = 2,
        .reset_reboot_seconds = 2,
    };
    esp_rmaker_system_service_enable(&system_serv_config);
    app_insights_enable();
    esp_rmaker_start();
}

#if CONFIG_EXAMPLE_RM_UI_ENABLE
static void network_task(void *arg)
{
    (void)arg;

#if CONFIG_EXAMPLE_RM_CLI_ENABLE
    app_cli_init();
#endif

    /* Initialise esp_wifi_remote first. This performs esp-hosted core
     * bring-up and makes the RPC channel ready. Sending the BT feature RPC
     * before this raced SDIO bring-up and could leave the following
     * esp_wifi_init() returning ESP_FAIL. */
    app_network_init();

    if (board_hosted_bt_init() != ESP_OK) {
        ESP_LOGW(TAG, "BT controller bring-up returned an error; BLE prov may fail");
    }

    rainmaker_agent_start();

#if CONFIG_EXAMPLE_RM_UI_ENABLE
    bsp_display_lock(0);
    lv_async_call(controller_name_async_refresh, NULL);
    bsp_display_unlock();
    esp_rmaker_common_register_commands();
    esp_rmaker_register_commands();
#endif

    ESP_LOGI(TAG, "network: app_network_start");
    esp_err_t err = app_network_start((app_network_pop_type_t)CONFIG_APP_POP_TYPE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not start network: %s", esp_err_to_name(err));
    }

    vTaskDelete(NULL);
}
#endif

void app_main(void)
{
#if !CONFIG_EXAMPLE_RM_UI_ENABLE
    app_driver_init();
#endif

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

#if CONFIG_EXAMPLE_RM_UI_ENABLE
    ESP_ERROR_CHECK(board_init());
    tile_size_init();
    screen_idle_init();
    scene_style_init();
    device_style_init();
    ui_screenshot_init();
    ui_prov_panel_init();
    rmaker_data_init();
    rmaker_data_set_schedules_fn(ui_schedules_apply_reported);
    ui_prefetch_kick();
    rmaker_data_set_marshaller(lvgl_marshaller);
    rmaker_data_set_params_transport(app_node_ctrl_set_node_params);
    user_profile_init();
#if CONFIG_EXAMPLE_RM_PROVISION_ENABLE
    provision_host_ui_register();
#endif

    ui_show_splash();
    vTaskDelay(pdMS_TO_TICKS(80));
    audio_chime_play_startup();
    ESP_ERROR_CHECK(board_install_touch_fix());
    xTaskCreate(network_task, "net_init", 8192, NULL, 5, NULL);
#else
#if CONFIG_EXAMPLE_RM_CLI_ENABLE
    app_cli_init();
#endif
    app_network_init();
    rainmaker_agent_start();
    err = app_network_start((app_network_pop_type_t)CONFIG_APP_POP_TYPE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not start network. Aborting!!!");
        vTaskDelay(5000 / portTICK_PERIOD_MS);
        abort();
    }
#endif
}

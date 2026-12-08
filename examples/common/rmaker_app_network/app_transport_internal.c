/*
   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

/* Transport-only build: network_provisioning has no network type
 * (CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE), so there is no Wi-Fi or Thread stack.
 * The node keeps a BLE session for the endpoints other modules add to it, such as
 * BLE local control, and never joins a network. */

#include <sdkconfig.h>
#include <esp_err.h>
#include <app_transport_internal.h>

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
#include <esp_log.h>
#include <esp_netif.h>
#include <network_provisioning/manager.h>
#include <network_provisioning/scheme_ble.h>

static const char *TAG = "app_transport";

#if CONFIG_APP_PROV_SECURITY_VERSION_2
static const char *sec_salt = NULL;
static const char *sec_verifier = NULL;
static size_t sec_salt_len = 0;
static size_t sec_verifier_len = 0;

void app_transport_internal_set_salt_verifier(const char *salt, size_t salt_len,
                                              const char *verifier, size_t verifier_len)
{
    sec_salt = salt;
    sec_salt_len = salt_len;
    sec_verifier = verifier;
    sec_verifier_len = verifier_len;
}
#endif /* CONFIG_APP_PROV_SECURITY_VERSION_2 */
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE */

esp_err_t app_transport_internal_init(void)
{
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    /* Initialize TCP/IP, as the Wi-Fi and Thread builds do in session only mode,
     * since RainMaker calls into lwIP unconditionally at boot. */
    esp_netif_init();
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE */
}

esp_err_t app_transport_internal_start(const char *pop, const char *service_name,
                                       uint8_t *mfg_data, size_t mfg_data_len)
{
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    /* network_provisioning forces NETWORK_PROV_MODE_SESSION_ONLY for this network
     * type. It is set here too, so the intent is explicit. */
    network_prov_mgr_config_t config = {
        .scheme = network_prov_scheme_ble,
        .mode = NETWORK_PROV_MODE_SESSION_ONLY,
        /* BLE stays up for the whole boot, so release Classic BT memory only. */
        .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BT,
    };
    esp_err_t err = network_prov_mgr_init(config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialise the provisioning manager: %s", esp_err_to_name(err));
        return err;
    }

#if CONFIG_APP_PROV_SECURITY_VERSION_2
    network_prov_security_t security = NETWORK_PROV_SECURITY_2;
    /* The manager keeps this pointer and dereferences it at handshake time. */
    static network_prov_security2_params_t sec2_params;
    sec2_params.salt = sec_salt;
    sec2_params.salt_len = sec_salt_len;
    sec2_params.verifier = sec_verifier;
    sec2_params.verifier_len = sec_verifier_len;
    network_prov_security2_params_t *sec_params = &sec2_params;
#else
    network_prov_security_t security = NETWORK_PROV_SECURITY_1;
    network_prov_security1_params_t *sec_params = pop;
#endif

    /* Same primary service UUID as the Wi-Fi and Thread builds, so clients find the
     * session the same way. Static: the scheme keeps this pointer and reads it when
     * it starts the advert. */
    static uint8_t custom_service_uuid[] = {
        /* 12th and 13th bytes will be replaced by internal bits. */
        0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
        0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02,
    };
    err = network_prov_scheme_ble_set_service_uuid(custom_service_uuid);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set the BLE service UUID: %s", esp_err_to_name(err));
        goto deinit;
    }
    if (mfg_data) {
        err = network_prov_scheme_ble_set_mfg_data(mfg_data, mfg_data_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set mfg data: %s", esp_err_to_name(err));
            goto deinit;
        }
    }

    ESP_LOGI(TAG, "Starting BLE session");
    /* No service key: it is only used by the SoftAP scheme. */
    err = network_prov_mgr_start_provisioning(security, (const void *) sec_params, service_name, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start the BLE session: %s", esp_err_to_name(err));
        goto deinit;
    }
    return ESP_OK;

deinit:
    network_prov_mgr_deinit();
    return err;
#else
    (void) pop;
    (void) service_name;
    (void) mfg_data;
    (void) mfg_data_len;
    return ESP_ERR_NOT_SUPPORTED;
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE */
}

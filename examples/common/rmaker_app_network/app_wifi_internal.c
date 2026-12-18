/*
   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <string.h>
#include <sdkconfig.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_idf_version.h>
#include <app_network.h>
#include <app_wifi_internal.h>
#include <esp_netif.h>

#include <network_provisioning/manager.h>
#ifdef CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE
#include <network_provisioning/scheme_ble.h>
#else /* CONFIG_APP_NETWORK_PROV_TRANSPORT_SOFTAP */
#include <network_provisioning/scheme_softap.h>
#endif /* CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE */

#include <app_wifi_internal.h>
#include <app_network.h>
#include <app_network_mode.h>

#if CONFIG_APP_PROV_SECURITY_VERSION_2
static const char *sec_salt = NULL;
static const char *sec_verifier = NULL;
static size_t sec_salt_len = 0;
static size_t sec_verifier_len = 0;

void app_wifi_internal_set_salt_verifier(const char *salt, size_t salt_len, const char *verifier, size_t verifier_len)
{
    sec_salt = salt;
    sec_salt_len = salt_len;
    sec_verifier = verifier;
    sec_verifier_len = verifier_len;
}
#endif

#define APP_PROV_STOP_ON_CREDS_MISMATCH

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
static const char* TAG = "app_wifi";

/* Masks a Wi-Fi passphrase for logs: keeps the first and last character and
 * replaces the rest with '*', so a wrong or truncated entry can be spotted
 * without printing the secret. Passphrases of 2 characters or fewer are fully
 * masked. */
static const char *mask_passphrase(const uint8_t *pass, size_t max_len, char *out, size_t out_len)
{
    size_t len = strnlen((const char *) pass, max_len);
    if (len == 0) {
        return "(none)";
    }
    if (len >= out_len) {
        len = out_len - 1;
    }
    for (size_t i = 0; i < len; i++) {
        out[i] = '*';
    }
    if (len > 2) {
        out[0] = (char) pass[0];
        out[len - 1] = (char) pass[len - 1];
    }
    out[len] = '\0';
    return out;
}

/* WiFi event handler for post-provisioning reconnection management.
 * This handler should only be active after provisioning succeeds or when device is already provisioned.
 * During provisioning, the network_provisioning component handles WiFi connections internally.
 */
static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                               int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Disconnected. Connecting to the AP again...");
        esp_wifi_connect();
    }
}

/* Event handler for provisioning events */
static void prov_event_handler(void* arg, esp_event_base_t event_base,
                          int32_t event_id, void* event_data)
{
    if (event_base == NETWORK_PROV_EVENT) {
        switch (event_id) {
            case NETWORK_PROV_START:
#if APP_NETWORK_BLE_PERSISTENT_SESSION
                ESP_LOGI(TAG, "BLE session started");
#else
                ESP_LOGI(TAG, "Provisioning started");
#endif
                break;
            case NETWORK_PROV_WIFI_CRED_RECV: {
                wifi_sta_config_t *wifi_sta_cfg = (wifi_sta_config_t *)event_data;
                char pass_masked[sizeof(wifi_sta_cfg->password) + 1];
                ESP_LOGI(TAG, "Received Wi-Fi credentials"
                         "\n\tSSID     : %.*s\n\tPassword : %s",
                         /* A 32-byte SSID is not NULL terminated */
                         (int) strnlen((const char *) wifi_sta_cfg->ssid, sizeof(wifi_sta_cfg->ssid)),
                         (const char *) wifi_sta_cfg->ssid,
                         mask_passphrase(wifi_sta_cfg->password, sizeof(wifi_sta_cfg->password),
                                         pass_masked, sizeof(pass_masked)));
                break;
            }
            case NETWORK_PROV_WIFI_CRED_FAIL: {
                network_prov_wifi_sta_fail_reason_t *reason = (network_prov_wifi_sta_fail_reason_t *)event_data;
                ESP_LOGE(TAG, "Provisioning failed!\n\tReason : %s"
                         "\n\tPlease reset to factory and retry provisioning",
                         (*reason == NETWORK_PROV_WIFI_STA_AUTH_ERROR) ?
                         "Wi-Fi station authentication failed" : "Wi-Fi access-point not found");
#ifdef CONFIG_APP_NETWORK_RESET_PROV_ON_FAILURE
                /* Reset the state machine on provisioning failure.
                 * This is enabled by the CONFIG_APP_NETWORK_RESET_PROV_ON_FAILURE configuration.
                 * It allows the provisioning manager to retry the provisioning process
                 * based on the number of attempts specified in wifi_conn_attempts. After attempting
                 * the maximum number of retries, the provisioning manager will reset the state machine
                 * and the provisioning process will be terminated.
                 */
                ESP_LOGI(TAG, "Failed to connect with provisioned AP, reseting provisioned credentials");
                network_prov_mgr_reset_wifi_sm_state_on_failure();
#endif // CONFIG_APP_NETWORK_RESET_PROV_ON_FAILURE
                break;
            }
            case NETWORK_PROV_WIFI_CRED_SUCCESS:
                ESP_LOGI(TAG, "Provisioning successful");
                /* After provisioning succeeds, register WiFi event handlers for reconnection management.
                 * The provisioning manager will deinit, so we need to handle WiFi reconnections ourselves.
                 */
                ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
                break;
            default:
                break;
        }
    }
}

static void wifi_init_sta()
{
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
}
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

esp_err_t app_wifi_internal_init(void)
{
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    /* Initialize TCP/IP. Required even without the Wi-Fi stack, since RainMaker
     * calls into lwIP unconditionally at boot. */
    esp_netif_init();
    /* Register event handler for Provisioning related events */
    ESP_ERROR_CHECK(esp_event_handler_register(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, &prov_event_handler, NULL));

#if APP_NETWORK_PROV_ENABLED
    /* Initialize Wi-Fi including netif with default config */
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = ESP_FAIL;
#if CONFIG_ESP_WIFI_REMOTE_ENABLED
    /* esp-hosted SDIO and its RPC dispatcher start asynchronously. A cold
     * Tab5 boot can reach this point before the C6 data path is TX-ready.
     * Retry instead of turning a transient ESP_FAIL into a panic. */
    for (int attempt = 1; attempt <= 5; attempt++) {
        err = esp_wifi_init(&cfg);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "esp_wifi_init failed (%s), retry %d/5",
                 esp_err_to_name(err), attempt);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#else
    err = esp_wifi_init(&cfg);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        return ESP_OK;
    }
#endif
    return err;
#endif /* APP_NETWORK_PROV_ENABLED */
    return ESP_OK;
#else /* CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD */
    return ESP_ERR_NOT_SUPPORTED;
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI */
}

esp_err_t app_wifi_internal_start(const char *pop, const char *service_name,
                                  const char *service_key, uint8_t *mfg_data,
                                  size_t mfg_data_len, bool *provisioned)
{
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    *provisioned = false;

    /* Configuration for the provisioning manager */
    network_prov_mgr_config_t config = {
#ifdef CONFIG_APP_NETWORK_RESET_PROV_ON_FAILURE
        .network_prov_wifi_conn_cfg = {
            .wifi_conn_attempts =  CONFIG_APP_NETWORK_PROV_MAX_RETRY_CNT,
        },
#endif
        /* What is the Provisioning Scheme that we want ?
         * network_prov_scheme_softap or network_prov_scheme_ble */
#ifdef CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE
        .scheme = network_prov_scheme_ble,
#else /* CONFIG_APP_NETWORK_PROV_TRANSPORT_SOFTAP */
        .scheme = network_prov_scheme_softap,
#endif /* CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE */

#if APP_NETWORK_BLE_PERSISTENT_SESSION
        /* BLE outlives provisioning, so release Classic BT memory only. */
        .mode = NETWORK_PROV_MODE_SESSION_ONLY,
        .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BT,
#else
        /* Any default scheme specific event handler that you would
         * like to choose. Since our example application requires
         * neither BT nor BLE, we can choose to release the associated
         * memory once provisioning is complete, or not needed
         * (in case when device is already provisioned). Choosing
         * appropriate scheme specific event handler allows the manager
         * to take care of this automatically. This can be set to
         * NETWORK_PROV_EVENT_HANDLER_NONE when using network_prov_scheme_softap*/
#ifdef CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE
        .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
#else /* CONFIG_APP_NETWORK_PROV_TRANSPORT_SOFTAP */
        .scheme_event_handler = NETWORK_PROV_EVENT_HANDLER_NONE,
#endif /* CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE */
#endif /* APP_NETWORK_BLE_PERSISTENT_SESSION */
    };

    /* Initialize provisioning manager with the
     * configuration parameters set above */
    ESP_ERROR_CHECK(network_prov_mgr_init(config));

    /* What is the security level that we want (0, 1, or 2):
     *      - NETWORK_PROV_SECURITY_0 is simply plain text communication.
     *      - NETWORK_PROV_SECURITY_1 is secure communication which consists of secure handshake
     *          using X25519 key exchange and proof of possession (pop) and AES-CTR
     *          for encryption/decryption of messages.
     *      - NETWORK_PROV_SECURITY_2 is SRP6a based authentication and key exchange
     *        + AES-GCM encryption/decryption of messages
     */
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

#ifdef CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE
    /* This step is only useful when scheme is wifi_prov_scheme_ble. This will
     * set a custom 128 bit UUID which will be included in the BLE advertisement
     * and will correspond to the primary GATT service that provides provisioning
     * endpoints as GATT characteristics. Each GATT characteristic will be
     * formed using the primary service UUID as base, with different auto assigned
     * 12th and 13th bytes (assume counting starts from 0th byte). The client side
     * applications must identify the endpoints by reading the User Characteristic
     * Description descriptor (0x2901) for each characteristic, which contains the
     * endpoint name of the characteristic */
    /* Static: the scheme keeps this pointer and reads it when it starts the advert. */
    static uint8_t custom_service_uuid[] = {
        /* This is a random uuid. This can be modified if you want to change the BLE uuid. */
        /* 12th and 13th bit will be replaced by internal bits. */
        0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
        0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02,
    };
    esp_err_t err = network_prov_scheme_ble_set_service_uuid(custom_service_uuid);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_prov_scheme_ble_set_service_uuid failed %d", err);
        return err;
    }
    if (mfg_data) {
        err = network_prov_scheme_ble_set_mfg_data(mfg_data, mfg_data_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set mfg data, err=0x%x", err);
            return err;
        }
    }
#endif /* CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE */

#if APP_NETWORK_PROV_ENABLED
    /* Let's find out if the device is provisioned */
    network_prov_mgr_is_wifi_provisioned(provisioned);
#endif /* APP_NETWORK_PROV_ENABLED */

    /* If device is not yet provisioned start provisioning service */
    if (!(*provisioned)) {
#if APP_NETWORK_PROV_ENABLED
        ESP_LOGI(TAG, "Starting provisioning");
#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT
        esp_netif_create_default_wifi_ap();
#endif
#if APP_NETWORK_BLE_PERSISTENT_SESSION
        /* Layer the provisioning endpoints on top of the BLE session. */
        ESP_ERROR_CHECK(network_prov_mgr_enable_provisioning());
#endif
#else
        ESP_LOGI(TAG, "Starting BLE session");
#endif /* APP_NETWORK_PROV_ENABLED */
        /* Start provisioning service */
        ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(security, (const void *) sec_params, service_name, service_key));
    } else {
        ESP_LOGI(TAG, "Already provisioned, starting Wi-Fi STA");
#if APP_NETWORK_BLE_PERSISTENT_SESSION
        /* Start the session without the provisioning endpoints, so that other
         * modules keep their endpoints and the stored credentials are left alone. */
        ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(security, (const void *) sec_params, service_name, service_key));
#else
        /* We don't need the manager as device is already provisioned,
         * so let's release its resources */
        network_prov_mgr_deinit();
#endif /* APP_NETWORK_BLE_PERSISTENT_SESSION */

        /* Register WiFi event handlers for reconnection management.
         * Since device is already provisioned, we need to handle WiFi reconnections ourselves.
         */
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));

        /* Start Wi-Fi station */
        wifi_init_sta();
    }
    return ESP_OK;
#else /* CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD */
    return ESP_ERR_NOT_SUPPORTED;
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI */
}

/*
   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <sdkconfig.h>
#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_assert.h>
#include <esp_idf_version.h>
#include <app_network.h>

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
#include <app_wifi_internal.h>
#include <esp_netif_types.h>
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI */
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
#include <esp_openthread_types.h>
#include <app_thread_internal.h>
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
#include <app_transport_internal.h>
#endif

#include <esp_mac.h>

#include <network_provisioning/manager.h>
#ifdef CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE
#include <network_provisioning/scheme_ble.h>
#else /* CONFIG_APP_NETOWRK_PROV_TRANSPORT_SOFTAP */
#include <network_provisioning/scheme_softap.h>
#endif /* CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE */

#ifdef CONFIG_APP_NETWORK_PROV_SHOW_QR
#include <qrcode.h>
#endif

#include <nvs.h>
#include <nvs_flash.h>
#include <esp_timer.h>
#include <app_network.h>
#include <app_network_mode.h>

ESP_EVENT_DEFINE_BASE(APP_NETWORK_EVENT);
static const char *TAG = "app_network";
#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
#ifndef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
/* A build with no network type never connects. */
static const int NETWORK_CONNECTED_EVENT = BIT0;
#endif
static const int NETWORK_PROV_ENDED_EVENT = BIT1;
static const int NETWORK_PROV_STARTED_EVENT = BIT2;
static EventGroupHandle_t network_event_group;
#endif /* CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION */

#define PROV_QR_VERSION "v1"

#define PROV_TRANSPORT_SOFTAP   "softap"
#define PROV_TRANSPORT_BLE      "ble"
#define QRCODE_BASE_URL         "https://rainmaker.espressif.com/qrcode.html"

#define RANDOM_NVS_PARTITION_NAME  CONFIG_APP_NETWORK_FACTORY_NVS_PARTITION_NAME
#define RANDOM_NVS_NAMESPACE       CONFIG_APP_NETWORK_PROV_DATA_NAMESPACE
#define RANDOM_NVS_KEY             CONFIG_APP_NETWORK_PROV_RANDOM_NVS_KEY

#define POP_STR_SIZE    9
static esp_timer_handle_t prov_stop_timer;
/* Preserve an init failure and return it from app_network_start(). Network
 * bring-up can fail transiently on hosted targets; aborting from
 * app_network_init() makes the UI controller reboot-loop instead of showing
 * an actionable offline state. */
static esp_err_t network_init_err = ESP_OK;
/* Timeout period in minutes */
#define APP_NETWORK_PROV_TIMEOUT_PERIOD   CONFIG_APP_NETWORK_PROV_TIMEOUT_PERIOD
/* Autofetch period in micro-seconds */
static uint64_t prov_timeout_period = (APP_NETWORK_PROV_TIMEOUT_PERIOD * 60 * 1000000LL);

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 3)
#define APP_PROV_STOP_ON_CREDS_MISMATCH
#elif (CONFIG_APP_NETWORK_PROV_MAX_RETRY_CNT > 0)
#warning "Provisioning window stop on max credentials failures, needs IDF version >= 5.1.3"
#endif

#ifdef CONFIG_APP_NETWORK_SHOW_DEMO_INTRO_TEXT

#define ESP_RAINMAKER_GITHUB_EXAMPLES_PATH  "https://github.com/espressif/esp-rainmaker/blob/master/examples"
#define ESP_RAINMAKER_INTRO_LINK    "https://rainmaker.espressif.com"
#define ESP_RMAKER_PHONE_APP_LINK   "http://bit.ly/esp-rmaker"
char esp_rainmaker_ascii_art[] = \
"  ______  _____ _____    _____            _____ _   _ __  __          _  ________ _____\n"\
" |  ____|/ ____|  __ \\  |  __ \\     /\\   |_   _| \\ | |  \\/  |   /\\   | |/ /  ____|  __ \\\n"\
" | |__  | (___ | |__) | | |__) |   /  \\    | | |  \\| | \\  / |  /  \\  | ' /| |__  | |__) |\n"\
" |  __|  \\___ \\|  ___/  |  _  /   / /\\ \\   | | | . ` | |\\/| | / /\\ \\ |  < |  __| |  _  /\n"\
" | |____ ____) | |      | | \\ \\  / ____ \\ _| |_| |\\  | |  | |/ ____ \\| . \\| |____| | \\ \\\n"\
" |______|_____/|_|      |_|  \\_\\/_/    \\_\\_____|_| \\_|_|  |_/_/    \\_\\_|\\_\\______|_|  \\_\\\n";

static void intro_print(bool provisioned)
{
    printf("####################################################################################################\n");
    printf("%s\n", esp_rainmaker_ascii_art);
    printf("Welcome to ESP RainMaker %s demo application!\n", RMAKER_DEMO_PROJECT_NAME);
    if (!provisioned) {
        printf("Follow these steps to get started:\n");
        printf("1. Download the ESP RainMaker phone app by visiting this link from your phone's browser:\n\n");
        printf("   %s\n\n", ESP_RMAKER_PHONE_APP_LINK);
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
        /* No network to add the device to: the app reaches it over the BLE session. */
        printf("2. Sign up and follow the steps on screen to add the device.\n");
#else
        printf("2. Sign up and follow the steps on screen to add the device to your Wi-Fi/Thread network.\n");
#endif
        printf("3. You are now ready to use the device and control it locally as well as remotely.\n");
        printf("   You can also use the Boot button on the board to control your device.\n");
    }
    printf("\nIf you want to reset network credentials, or reset to factory, press and hold the Boot button.\n");
    printf("\nThis application uses ESP RainMaker, which is based on ESP IDF.\n");
    printf("Check out the source code for this application here:\n   %s/%s\n",
            ESP_RAINMAKER_GITHUB_EXAMPLES_PATH, RMAKER_DEMO_PROJECT_NAME);
    printf("\nPlease visit %s for additional information.\n\n", ESP_RAINMAKER_INTRO_LINK);
    printf("####################################################################################################\n");
}

#else

static void intro_print(bool provisioned)
{
    /* Do nothing */
}

#endif /* !APP_NETWORK_SHOW_DEMO_INTRO_TEXT */

#ifdef CONFIG_APP_NETWORK_PROV_SHOW_QR
static esp_err_t qrcode_display(const char *text)
{
#define MAX_QRCODE_VERSION 5
    esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    cfg.max_qrcode_version = MAX_QRCODE_VERSION;
    return esp_qrcode_generate(&cfg, text);
}
#endif

/** Default manufacturing data prefix */
static app_network_mfg_data_prefix_t g_mfg_data_prefix = {
    .header = {MFG_DATA_HEADER},
    .app_id = {MFG_DATA_APP_ID},
    .version = MFG_DATA_VERSION,
    .customer_id = {MFG_DATA_CUSTOMER_ID},
};
static uint8_t *custom_mfg_data = NULL;
static size_t custom_mfg_data_len = 0;

esp_err_t app_network_set_custom_mfg_data_prefix(const app_network_mfg_data_prefix_t *mfg_data_prefix)
{
    if (!mfg_data_prefix) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(&g_mfg_data_prefix, mfg_data_prefix, sizeof(app_network_mfg_data_prefix_t));
    return ESP_OK;
}

esp_err_t app_network_set_custom_mfg_data(uint16_t device_type, uint8_t device_subtype)
{
    size_t mfg_data_len = sizeof(g_mfg_data_prefix) + 4; // 4 bytes of device type, subtype, and extra-code
    custom_mfg_data = (uint8_t *)malloc(mfg_data_len);
    if (custom_mfg_data == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory to custom mfg data");
        return ESP_ERR_NO_MEM;
    }

    ESP_STATIC_ASSERT(sizeof(app_network_mfg_data_prefix_t) == 8, "g_mfg_data_prefix size is not 8");
    memcpy(custom_mfg_data, &g_mfg_data_prefix, sizeof(app_network_mfg_data_prefix_t));
    custom_mfg_data[8] = 0xff & (device_type >> 8);
    custom_mfg_data[9] = 0xff & device_type;
    custom_mfg_data[10] = device_subtype;
    custom_mfg_data[11] = MFG_DATA_DEVICE_EXTRA_CODE;
    custom_mfg_data_len = mfg_data_len;
    ESP_LOG_BUFFER_HEXDUMP("tag", custom_mfg_data, mfg_data_len, 3);
    return ESP_OK;
}

#if CONFIG_APP_PROV_SECURITY_VERSION_2
#include <esp_srp.h>
#define PROV_SEC2_USERNAME          "wifiprov"

/* The salt-verifier pair is derived at runtime from (PROV_SEC2_USERNAME, PoP)
 * on first boot and cached in factory NVS. Subsequent boots reuse the cached
 * pair, since the PoP is stable across boots (derived from factory random bytes
 * for POP_TYPE_RANDOM, or a user-supplied fixed PoP).
 *
 * NOTE: For production cases, the salt-verifier pair may be pre-provisioned into
 * the factory NVS at manufacturing time. If so, the pre-provisioned pair will be
 * read and used as-is, and the runtime generation will be skipped.
 */
#define SEC2_SALT_KEY               "sec2_salt"
#define SEC2_VERIFIER_KEY           "sec2_verifier"
#define SEC2_SALT_LEN               16

static esp_err_t read_sec2_blob_from_nvs(const char *key, uint8_t **bytes, size_t *len)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(RANDOM_NVS_PARTITION_NAME, RANDOM_NVS_NAMESPACE,
                                            NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return ESP_FAIL;
    }
    size_t blob_len = 0;
    err = nvs_get_blob(handle, key, NULL, &blob_len);
    if (err != ESP_OK || blob_len == 0) {
        nvs_close(handle);
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t *buf = calloc(1, blob_len);
    if (!buf) {
        nvs_close(handle);
        return ESP_ERR_NO_MEM;
    }
    err = nvs_get_blob(handle, key, buf, &blob_len);
    nvs_close(handle);
    if (err != ESP_OK) {
        free(buf);
        return err;
    }
    *bytes = buf;
    *len = blob_len;
    return ESP_OK;
}

static esp_err_t store_sec2_blob_to_nvs(const char *key, const void *bytes, size_t len)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(RANDOM_NVS_PARTITION_NAME, RANDOM_NVS_NAMESPACE,
                                            NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, key, bytes, len);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t get_or_generate_sec2_salt_verifier(const char *username, const char *pop,
                                                    const char **salt_out, size_t *salt_len_out,
                                                    const char **verifier_out, size_t *verifier_len_out)
{
    uint8_t *salt = NULL;
    uint8_t *verifier = NULL;
    size_t salt_len = 0;
    size_t verifier_len = 0;

    esp_err_t err = read_sec2_blob_from_nvs(SEC2_SALT_KEY, &salt, &salt_len);
    if (err == ESP_OK) {
        err = read_sec2_blob_from_nvs(SEC2_VERIFIER_KEY, &verifier, &verifier_len);
    }

    if (err != ESP_OK) {
        free(salt); salt = NULL; salt_len = 0;
        free(verifier); verifier = NULL; verifier_len = 0;

        ESP_LOGI(TAG, "Generating sec2 salt-verifier for username '%s'", username);
        int gen_verifier_len = 0;
        esp_err_t ret = esp_srp_gen_salt_verifier(username, strlen(username), pop, strlen(pop),
                                                  (char **) &salt, SEC2_SALT_LEN,
                                                  (char **) &verifier, &gen_verifier_len);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to generate sec2 salt-verifier: %d", ret);
            return ret;
        }
        salt_len = SEC2_SALT_LEN;
        verifier_len = (size_t) gen_verifier_len;

        if (store_sec2_blob_to_nvs(SEC2_SALT_KEY, salt, salt_len) != ESP_OK ||
            store_sec2_blob_to_nvs(SEC2_VERIFIER_KEY, verifier, verifier_len) != ESP_OK) {
            ESP_LOGW(TAG, "Failed to persist sec2 salt-verifier to NVS; will regenerate next boot");
        } else {
            ESP_LOGI(TAG, "Stored sec2 salt-verifier to NVS for later use");
        }
    } else {
        ESP_LOGI(TAG, "Reusing cached sec2 salt-verifier from NVS");
    }

    *salt_out = (const char *) salt;
    *salt_len_out = salt_len;
    *verifier_out = (const char *) verifier;
    *verifier_len_out = verifier_len;
    return ESP_OK;
}
#endif

static void app_network_print_qr(const char *name, const char *username, const char *pop, const char *transport)
{
    if (!name || !transport) {
        ESP_LOGW(TAG, "Cannot generate QR code payload. Data missing.");
        return;
    }
    char payload[150];
#ifdef CONFIG_APP_NETWORK_PROV_COMPACT_QR
    char transport_char = (strcmp(transport, PROV_TRANSPORT_BLE) == 0) ? 'b' : 's';
    if (pop) {
        snprintf(payload, sizeof(payload), "NP:%s|%s|%c", name, pop, transport_char);
    } else {
        snprintf(payload, sizeof(payload), "NP:%s||%c", name, transport_char);
    }
#else
    if (pop) {
#if CONFIG_APP_PROV_SECURITY_VERSION_2
        snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\"" \
                ",\"username\":\"%s\",\"pop\":\"%s\",\"transport\":\"%s\"}",
                PROV_QR_VERSION, name, username, pop, transport);
#else
        snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\"" \
                ",\"pop\":\"%s\",\"transport\":\"%s\"}",
                PROV_QR_VERSION, name, pop, transport);
#endif
    } else {
        snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\"" \
                ",\"transport\":\"%s\"}",
                PROV_QR_VERSION, name, transport);
    }
#endif /* CONFIG_APP_NETWORK_PROV_COMPACT_QR */
#ifdef CONFIG_APP_NETWORK_PROV_SHOW_QR
#if APP_NETWORK_PROV_ENABLED
    ESP_LOGI(TAG, "Scan this QR code from the ESP RainMaker phone app for Provisioning.");
#else
    ESP_LOGI(TAG, "Scan this QR code from the ESP RainMaker phone app for BLE local control.");
#endif
    qrcode_display(payload);
#endif /* CONFIG_APP_NETWORK_PROV_SHOW_QR */
    ESP_LOGI(TAG, "If QR code is not visible, copy paste the below URL in a browser.\n%s?data=%s", QRCODE_BASE_URL, payload);
    esp_event_post(APP_NETWORK_EVENT, APP_NETWORK_EVENT_QR_DISPLAY, payload, strlen(payload) + 1, portMAX_DELAY);
}

/* Free random_bytes after use only if function returns ESP_OK */
static esp_err_t read_random_bytes_from_nvs(uint8_t **random_bytes, size_t *len)
{
    nvs_handle handle;
    esp_err_t err;
    *len = 0;

    /* Check if the partition details are valid */
    ESP_STATIC_ASSERT(sizeof(RANDOM_NVS_PARTITION_NAME) > 1, "Factory NVS partition name is not set. Please set it in the project configuration.");
    ESP_STATIC_ASSERT(sizeof(RANDOM_NVS_NAMESPACE) > 1, "Provisioning NVS namespace is not set. Please set it in the project configuration.");
    ESP_STATIC_ASSERT(sizeof(RANDOM_NVS_KEY) > 1, "Provisioning Random NVS key is not set. Please set it in the project configuration.");

    /* Open the NVS partition and read the random bytes */
    if ((err = nvs_open_from_partition(RANDOM_NVS_PARTITION_NAME, RANDOM_NVS_NAMESPACE,
                                NVS_READONLY, &handle)) != ESP_OK) {
        ESP_LOGD(TAG, "NVS open for %s %s %s failed with error %d", RANDOM_NVS_PARTITION_NAME, RANDOM_NVS_NAMESPACE, RANDOM_NVS_KEY, err);
        return ESP_FAIL;
    }

    if ((err = nvs_get_blob(handle, RANDOM_NVS_KEY, NULL, len)) != ESP_OK) {
        ESP_LOGD(TAG, "Error %d. Failed to read key %s.", err, RANDOM_NVS_KEY);
        nvs_close(handle);
        return ESP_ERR_NOT_FOUND;
    }

    *random_bytes = calloc(*len, 1);
    if (*random_bytes) {
        nvs_get_blob(handle, RANDOM_NVS_KEY, *random_bytes, len);
        nvs_close(handle);
        return ESP_OK;
    }
    nvs_close(handle);
    return ESP_ERR_NO_MEM;
}

static char *custom_pop;
/* Initial value is meaningless — s_pop_type_cached guards every read. */
static app_network_pop_type_t s_cached_pop_type;
static bool s_pop_type_cached = false;

esp_err_t app_network_set_custom_pop(const char *pop)
{
    /* NULL is not a valid custom PoP. */
    if (!pop) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Freeing up the PoP in case it is already allocated */
    if (custom_pop) {
        free(custom_pop);
        custom_pop = NULL;
    }

    custom_pop = strdup(pop);
    if (!custom_pop) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t get_device_service_name(char *service_name, size_t max)
{
    uint8_t *nvs_random = NULL;
    const char *ssid_prefix = CONFIG_APP_NETWORK_PROV_NAME_PREFIX;
    size_t nvs_random_size = 0;
    if ((read_random_bytes_from_nvs(&nvs_random, &nvs_random_size) != ESP_OK) || nvs_random_size < 3) {
        uint8_t mac_addr[6];
        esp_read_mac(mac_addr, ESP_MAC_BASE);
        snprintf(service_name, max, "%s_%02x%02x%02x", ssid_prefix, mac_addr[3], mac_addr[4], mac_addr[5]);
    } else {
        snprintf(service_name, max, "%s_%02x%02x%02x", ssid_prefix, nvs_random[nvs_random_size - 3],
                nvs_random[nvs_random_size - 2], nvs_random[nvs_random_size - 1]);
    }
    if (nvs_random) {
        free(nvs_random);
    }
    return ESP_OK;
}


char *app_network_get_device_pop(app_network_pop_type_t pop_type)
{
#if CONFIG_APP_PROV_SECURITY_VERSION_1
    if (pop_type == POP_TYPE_NONE) {
        return NULL;
    }
#endif
    if (pop_type == POP_TYPE_CUSTOM) {
        if (!custom_pop) {
            ESP_LOGE(TAG, "Custom PoP not set. Please use app_wifi_set_custom_pop().");
            return NULL;
        }
        return strdup(custom_pop);
    }
    char *pop = calloc(1, POP_STR_SIZE);
    if (!pop) {
        ESP_LOGE(TAG, "Failed to allocate memory for PoP.");
        return NULL;
    }

    if (pop_type == POP_TYPE_MAC) {
        uint8_t mac_addr[6];
        esp_err_t err = esp_read_mac(mac_addr, ESP_MAC_BASE);
        if (err == ESP_OK) {
            snprintf(pop, POP_STR_SIZE, "%02x%02x%02x%02x", mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);
            return pop;
        } else {
            ESP_LOGE(TAG, "Failed to get MAC address to generate PoP.");
            goto pop_err;
        }
    } else if (pop_type == POP_TYPE_RANDOM) {
        uint8_t *nvs_random = NULL;
        size_t nvs_random_size = 0;
        if ((read_random_bytes_from_nvs(&nvs_random, &nvs_random_size) != ESP_OK) || nvs_random_size < 4) {
            ESP_LOGE(TAG, "Failed to read random bytes from NVS to generate PoP.");
            if (nvs_random) {
                free(nvs_random);
            }
            goto pop_err;
        } else {
            snprintf(pop, POP_STR_SIZE, "%02x%02x%02x%02x", nvs_random[0], nvs_random[1], nvs_random[2], nvs_random[3]);
            free(nvs_random);
            return pop;
        }
    }
pop_err:
    free(pop);
    return NULL;
}

char *app_network_get_device_pop_default(void)
{
    if (!s_pop_type_cached) {
        ESP_LOGW(TAG, "PoP type not cached. Call app_network_start() first.");
        return NULL;
    }
    return app_network_get_device_pop(s_cached_pop_type);
}

char *app_network_get_device_service_name(void)
{
    /* Buffer size: prefix + "_" + 6 hex chars + null terminator */
    size_t buf_size = strlen(CONFIG_APP_NETWORK_PROV_NAME_PREFIX) + 1 + 6 + 1;
    char *service_name = malloc(buf_size);
    if (!service_name) {
        return NULL;
    }
    if (get_device_service_name(service_name, buf_size) != ESP_OK) {
        free(service_name);
        return NULL;
    }
    return service_name;
}

static void network_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);

#ifdef APP_PROV_STOP_ON_CREDS_MISMATCH
static int pop_failed_cnt;
#if APP_NETWORK_PROV_ENABLED
/* Count wrong PoP attempts only while the provisioning endpoints are live, so
 * that a failed login on a plain session cannot stop it. */
static void app_network_arm_pop_lockout(void)
{
    pop_failed_cnt = 0;
    ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, &network_event_handler, NULL));
}
#endif /* APP_NETWORK_PROV_ENABLED */

static void app_network_disarm_pop_lockout(void)
{
    esp_event_handler_unregister(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, &network_event_handler);
}
#endif

static void network_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{

#ifdef APP_PROV_STOP_ON_CREDS_MISMATCH
    if (event_base == PROTOCOMM_SECURITY_SESSION_EVENT) {
        switch (event_id) {
            case PROTOCOMM_SECURITY_SESSION_SETUP_OK:
                ESP_LOGI(TAG, "Secured session established!");
                break;
            case PROTOCOMM_SECURITY_SESSION_INVALID_SECURITY_PARAMS:
                /* fall-through */
            case PROTOCOMM_SECURITY_SESSION_CREDENTIALS_MISMATCH:
                ESP_LOGE(TAG, "Received incorrect PoP or invalid security params! event: %d", (int) event_id);
                if (CONFIG_APP_NETWORK_PROV_MAX_POP_MISMATCH &&
                        (++pop_failed_cnt >= CONFIG_APP_NETWORK_PROV_MAX_POP_MISMATCH)) {
                    /* stop provisioning for security reasons */
                    app_network_disarm_pop_lockout();
                    network_prov_mgr_stop_provisioning();
                    ESP_LOGW(TAG, "Max PoP attempts reached! Provisioning disabled for security reasons. Please reboot device to restart provisioning");
                    esp_event_post(APP_NETWORK_EVENT, APP_NETWORK_EVENT_PROV_CRED_MISMATCH, NULL, 0, portMAX_DELAY);
                }
                break;
            default:
                break;
        }
    }
#endif /* APP_PROV_STOP_ON_CREDS_MISMATCH */
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Connected with IP Address:" IPSTR, IP2STR(&event->ip_info.ip));
#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
        /* Signal main application to continue execution */
        xEventGroupSetBits(network_event_group, NETWORK_CONNECTED_EVENT);
#endif /* CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION */
    }
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI */
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    if (event_base == OPENTHREAD_EVENT && event_id == OPENTHREAD_EVENT_ATTACHED) {
#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
        /* Signal main application to continue execution */
        xEventGroupSetBits(network_event_group, NETWORK_CONNECTED_EVENT);
#endif /* CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION */
    }
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD */
    if (event_base == NETWORK_PROV_EVENT && event_id == NETWORK_PROV_END) {
        if (prov_stop_timer) {
            esp_timer_stop(prov_stop_timer);
            esp_timer_delete(prov_stop_timer);
            prov_stop_timer = NULL;
        }
#ifdef APP_PROV_STOP_ON_CREDS_MISMATCH
        /* Provisioning is complete, so a later failed login must not be counted
         * against the PoP lockout. */
        app_network_disarm_pop_lockout();
#endif
#if !APP_NETWORK_BLE_PERSISTENT_SESSION
        network_prov_mgr_deinit();
#endif

#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
        /* Signal main application that provisioning has ended */
        xEventGroupSetBits(network_event_group, NETWORK_PROV_ENDED_EVENT);
#endif /* !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION */
    }
}

bool app_network_provides_network(void)
{
    return APP_NETWORK_PROV_ENABLED;
}

void app_network_init()
{
    network_init_err = ESP_OK;

    /* Initialize the event loop, if not done already. */
    esp_err_t err = esp_event_loop_create_default();
    /* If the default event loop is already initialized, we get ESP_ERR_INVALID_STATE */
    if (err != ESP_OK) {
        if (err == ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Event loop creation failed with ESP_ERR_INVALID_STATE. Proceeding since it must have been created elsewhere.");
        } else {
            ESP_LOGE(TAG, "Failed to create default event loop, err = %x", err);
            return;
        }
    }
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    err = app_wifi_internal_init();
    if (err != ESP_OK) {
        network_init_err = err;
        ESP_LOGE(TAG, "Wi-Fi initialization failed: %s",
                 esp_err_to_name(err));
        return;
    }
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    ESP_ERROR_CHECK(thread_init());
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    ESP_ERROR_CHECK(app_transport_internal_init());
#endif
#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
    network_event_group = xEventGroupCreate();
#endif /* CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION */
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &network_event_handler, NULL));
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    ESP_ERROR_CHECK(esp_event_handler_register(OPENTHREAD_EVENT, ESP_EVENT_ANY_ID, &network_event_handler, NULL));
#endif
    ESP_ERROR_CHECK(esp_event_handler_register(NETWORK_PROV_EVENT, NETWORK_PROV_END, &network_event_handler, NULL));
}

static void app_network_prov_stop(void *priv)
{
    ESP_LOGW(TAG, "Provisioning timed out. Please reboot device to restart provisioning.");
    network_prov_mgr_stop_provisioning();
    esp_event_post(APP_NETWORK_EVENT, APP_NETWORK_EVENT_PROV_TIMEOUT, NULL, 0, portMAX_DELAY);
}

esp_err_t app_network_start_timer(void)
{
    if (prov_timeout_period == 0) {
        return ESP_OK;
    }
    esp_timer_create_args_t prov_stop_timer_conf = {
        .callback = app_network_prov_stop,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "app_wifi_prov_stop_tm"
    };
    if (esp_timer_create(&prov_stop_timer_conf, &prov_stop_timer) == ESP_OK) {
        esp_timer_start_once(prov_stop_timer, prov_timeout_period);
        ESP_LOGI(TAG, "Provisioning will auto stop after %d minute(s).",
                APP_NETWORK_PROV_TIMEOUT_PERIOD);
        return ESP_OK;
    } else {
        ESP_LOGE(TAG, "Failed to create Provisioning auto stop timer.");
    }
    return ESP_FAIL;
}

esp_err_t app_network_start(app_network_pop_type_t pop_type)
{
    if (network_init_err != ESP_OK) {
        ESP_LOGE(TAG, "Network stack is unavailable: %s",
                 esp_err_to_name(network_init_err));
        return network_init_err;
    }

    /* Cache the pop_type for later use by app_network_get_device_pop_default() */
    s_cached_pop_type = pop_type;
    s_pop_type_cached = true;

    /* What is the Device Service Name that we want
     * This translates to :
     *     - device name when scheme is network_prov_scheme_ble/wifi_prov_scheme_ble
     * Buffer size: prefix + "_" + 6 hex chars + null terminator
     */
    char service_name[strlen(CONFIG_APP_NETWORK_PROV_NAME_PREFIX) + 1 + 6 + 1];
    get_device_service_name(service_name, sizeof(service_name));

    char *pop = NULL;
    /* Do we want a proof-of-possession (ignored if Security 0 is selected):
     *      - this should be a string with length > 0
     *      - NULL if not used
     *
     * For sec2 (SRP6a), the pop is not sent over the air, but it is still
     * shown in the QR code so the phone app can derive the salt/verifier
     * client-side (username + password) to run its SRP session.
     */
    pop = app_network_get_device_pop(pop_type);
#if CONFIG_APP_PROV_SECURITY_VERSION_1
    if ((pop_type != POP_TYPE_NONE) && (pop == NULL)) {
        return ESP_ERR_NO_MEM;
    }
#else
    if (pop == NULL) {
        return ESP_ERR_NO_MEM;
    }
#endif

    /* What is the service key (Wi-Fi password)
     * NULL = Open network
     * This is ignored when scheme is network_prov_scheme_ble/wifi_prov_scheme_ble
     */
    const char *service_key = NULL;
    esp_err_t err = ESP_OK;
    bool provisioned = false;

#if CONFIG_APP_PROV_SECURITY_VERSION_2
    if (!pop) {
        ESP_LOGE(TAG, "PoP is required for security version 2");
        return ESP_ERR_INVALID_ARG;
    }
    const char *salt = NULL;
    const char *verifier = NULL;
    const char *username = PROV_SEC2_USERNAME;
    size_t salt_len = 0;
    size_t verifier_len = 0;
    esp_err_t sv_err = get_or_generate_sec2_salt_verifier(username, pop,
                                                          &salt, &salt_len,
                                                          &verifier, &verifier_len);
    if (sv_err != ESP_OK) {
        free(pop);
        return sv_err;
    }

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    app_wifi_internal_set_salt_verifier(salt, salt_len, verifier, verifier_len);
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    app_thread_internal_set_salt_verifier(salt, salt_len, verifier, verifier_len);
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    app_transport_internal_set_salt_verifier(salt, salt_len, verifier, verifier_len);
#endif
#else
    const char *username = NULL;
#endif

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    err = app_wifi_internal_start(pop, service_name, service_key, custom_mfg_data, custom_mfg_data_len, &provisioned);
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    err = thread_start(pop, service_name, service_key, custom_mfg_data, custom_mfg_data_len, &provisioned);
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    /* No network to provision: provisioned stays false, so the QR code for the
     * BLE session is shown on every boot, as in session only mode. */
    err = app_transport_internal_start(pop, service_name, custom_mfg_data, custom_mfg_data_len);
#endif
    (void) service_key;
    if (err != ESP_OK) {
        free(pop);
        return err;
    }
    if (!provisioned) {
#ifdef CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE
        app_network_print_qr(service_name, username, pop, PROV_TRANSPORT_BLE);
#else /* CONFIG_APP_NETWORK_PROV_TRANSPORT_SOFTAP */
        app_network_print_qr(service_name, username, pop, PROV_TRANSPORT_SOFTAP);
#endif /* CONFIG_APP_NETWORK_PROV_TRANSPORT_BLE */
#if APP_NETWORK_PROV_ENABLED
        app_network_start_timer();
#ifdef APP_PROV_STOP_ON_CREDS_MISMATCH
        app_network_arm_pop_lockout();
#endif
#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
        /* Signal main application that provisioning has started */
        xEventGroupSetBits(network_event_group, NETWORK_PROV_STARTED_EVENT);
#endif /* CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION */
#endif /* APP_NETWORK_PROV_ENABLED */
    }
#if APP_NETWORK_BLE_PERSISTENT_SESSION
    else {
        /* The BLE session runs even when already provisioned, so print what a
         * client needs to connect to it. */
        ESP_LOGI(TAG, "BLE session started. Device Name: %s, PoP: %s",
                 service_name, pop ? pop : "none");
    }
#endif /* APP_NETWORK_BLE_PERSISTENT_SESSION */
    free(pop);
    intro_print(provisioned);
    if (custom_mfg_data) {
        free(custom_mfg_data);
        custom_mfg_data = NULL;
        custom_mfg_data_len = 0;
    }
#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION && APP_NETWORK_PROV_ENABLED
    /* Wait for Network connection.
     * Skipped for BLE-local-control-only nodes, which never bring up the network
     * stack and would otherwise block here forever. */
    xEventGroupWaitBits(network_event_group, NETWORK_CONNECTED_EVENT, false, true, portMAX_DELAY);
#endif /* !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION && APP_NETWORK_PROV_ENABLED */
    return err;
}

#if !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
esp_err_t app_network_wait_for_network_prov_ended(void) {
    /* Ignore if provisioning has not started */
    EventBits_t bits = xEventGroupGetBits(network_event_group);
    if (!(bits & NETWORK_PROV_STARTED_EVENT)) {
        return ESP_OK;
    }

    /* Wait for provisioning to end */
    bits = xEventGroupWaitBits(network_event_group, NETWORK_PROV_ENDED_EVENT, false, true, portMAX_DELAY);
    bool ended = (bits & NETWORK_PROV_ENDED_EVENT);

    /* Clear bits */
    xEventGroupClearBits(network_event_group, NETWORK_PROV_STARTED_EVENT | NETWORK_PROV_ENDED_EVENT);
    return ended ? ESP_OK : ESP_ERR_TIMEOUT;
}
#endif /* !CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION */

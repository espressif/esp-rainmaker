/*
 * SPDX-FileCopyrightText: 2020-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>
#include <json_parser.h>
#include <json_generator.h>
#include <freertos/FreeRTOS.h>
#include <freertos/timers.h>
#include <esp_log.h>
#include <esp_system.h>
#include <nvs.h>
#include <string.h>
#include <esp_rmaker_work_queue.h>
#include <esp_rmaker_core.h>
#include <esp_rmaker_ota.h>
#include <esp_rmaker_utils.h>
#include <esp_rmaker_common_events.h>
#include <time.h>

#include "esp_rmaker_internal.h"
#include "esp_rmaker_ota_internal.h"
#include "esp_rmaker_mqtt.h"
#include "esp_rmaker_mqtt_topics.h"

#ifdef CONFIG_ESP_RMAKER_OTA_AUTOFETCH
/* Use FreeRTOS timer instead */
static TimerHandle_t ota_autofetch_timer;
/* Autofetch period in hours */
#define OTA_AUTOFETCH_PERIOD   CONFIG_ESP_RMAKER_OTA_AUTOFETCH_PERIOD
/* Convert hours directly to ticks in 64-bit. Going through pdMS_TO_TICKS()
 * overflows uint32_t for periods >= ~12 h at a 100 Hz tick rate.
 */
#define OTA_AUTOFETCH_PERIOD_TICKS \
    ((TickType_t)((uint64_t)OTA_AUTOFETCH_PERIOD * 3600ULL * configTICK_RATE_HZ))
#endif /* CONFIG_ESP_RMAKER_OTA_AUTOFETCH */

static const char *TAG = "esp_rmaker_ota_using_topics";

/* OTA fetch retry configuration */
#define OTA_FETCH_TIMEOUT_SECONDS   60
/* A disconnect this soon after a fetch may have swallowed the cloud's reply; fetch again on reconnect */
#define OTA_FETCH_REPLY_WINDOW_SECONDS 60
#define OTA_FETCH_RETRY_BASE_DELAY  30
#define OTA_FETCH_MAX_RETRIES       5



/* OTA fetch state management structure */
typedef struct {
    int expected_msg_id;
    unsigned int retry_count;
    bool fetch_in_progress;
    esp_event_handler_instance_t published_handler_instance;
    TimerHandle_t timeout_timer;  /* Timer for PUBACK timeout */
} ota_fetch_state_t;

static ota_fetch_state_t g_ota_fetch_state = {0};

/* otaurl subscription tracking, see ota_sub_event_handler().
 * s_fetch_on_ack: fetch once more when the subscription is (re-)acknowledged, because something may
 * have been missed while it was not active: the reply to a fetch that went out before the
 * acknowledgement, a job pushed while the broker had rejected or dropped the subscription, or the
 * reply to a fetch that was still outstanding when the connection dropped.
 * s_fetch_reply_pending / s_fetch_sent_tick: a fetch went out and no otaurl message has arrived
 * since. The cloud sends nothing when there is no job, so this cannot be told from "no job" and is
 * only trusted within OTA_FETCH_REPLY_WINDOW_SECONDS of the fetch.
 * All of this is shared between the fetch path, the MQTT task and the event loop task, hence the
 * critical section.
 */
static char s_otaurl_topic[MQTT_TOPIC_BUFFER_SIZE];
static bool s_otaurl_sub_acked;
static bool s_fetch_on_ack;
static bool s_fetch_reply_pending;
static TickType_t s_fetch_sent_tick;
static portMUX_TYPE s_ota_sub_lock = portMUX_INITIALIZER_UNLOCKED;

/* Forward declarations */
static void ota_fetch_schedule_retry(void);
#ifdef CONFIG_ESP_RMAKER_OTA_AUTOFETCH
static void esp_rmaker_ota_autofetch_cleanup(void);
#endif

/* Helper functions for OTA fetch reliability */
static void ota_fetch_cleanup(void)
{
    if (g_ota_fetch_state.timeout_timer) {
        xTimerStop(g_ota_fetch_state.timeout_timer, portMAX_DELAY);
        xTimerDelete(g_ota_fetch_state.timeout_timer, portMAX_DELAY);
        g_ota_fetch_state.timeout_timer = NULL;
    }

    if (g_ota_fetch_state.published_handler_instance) {
        esp_event_handler_instance_unregister(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_PUBLISHED,
                                             g_ota_fetch_state.published_handler_instance);
        g_ota_fetch_state.published_handler_instance = NULL;
    }

    /* Reset state for next use instead of freeing */
    memset(&g_ota_fetch_state, 0, sizeof(g_ota_fetch_state));
}

/* Abandon a fetch that was waiting for its PUBACK when the connection dropped. It will not get one:
 * esp-mqtt drops the publish from its outbox after CONFIG_MQTT_OUTBOX_EXPIRED_TIMEOUT_MS, and the
 * stale "in progress" state would otherwise make the refetch on re-subscribe a no-op and leave
 * recovery to the PUBACK timeout (a minute) plus its retry delay. retry_count is preserved, so a
 * reconnect does not reset the existing backoff.
 */
static void ota_fetch_abort_in_flight(void)
{
    if (!g_ota_fetch_state.fetch_in_progress) {
        return;
    }
    ESP_LOGW(TAG, "Disconnected while an OTA fetch was in flight. Abandoning it.");
    unsigned int retry_count = g_ota_fetch_state.retry_count;
    ota_fetch_cleanup();
    g_ota_fetch_state.retry_count = retry_count;
}

static void ota_fetch_timeout_work_fn(void *priv_data)
{
    /* Timeout case: No PUBACK received within timeout period */
    ESP_LOGW(TAG, "OTA fetch timeout - no PUBACK received");
    g_ota_fetch_state.fetch_in_progress = false;

    /* Delete the one-shot timer that just fired; otherwise the next attempt's
     * xTimerCreate() in __esp_rmaker_ota_fetch() leaks this handle.
     */
    if (g_ota_fetch_state.timeout_timer) {
        xTimerDelete(g_ota_fetch_state.timeout_timer, 0);
        g_ota_fetch_state.timeout_timer = NULL;
    }

    /* Clean up current attempt */
    if (g_ota_fetch_state.published_handler_instance) {
        esp_event_handler_instance_unregister(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_PUBLISHED,
                                             g_ota_fetch_state.published_handler_instance);
        g_ota_fetch_state.published_handler_instance = NULL;
    }

    /* Schedule retry using common retry logic */
    ota_fetch_schedule_retry();
}

/* The timeout's work runs on the work queue, the task that runs the fetch it ends, so one task changes the fetch's
 * state; a timer whose work the full queue refuses starts again to add it after another period.
 */
static void ota_fetch_timeout_timer_cb(TimerHandle_t xTimer)
{
    if (esp_rmaker_work_queue_add_task(ota_fetch_timeout_work_fn, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to queue OTA fetch timeout");
        xTimerStart(xTimer, 0);
    }
}



static void ota_fetch_mqtt_event_handler(void *arg, esp_event_base_t event_base,
                                          int32_t event_id, void *event_data)
{
    if (!event_data || event_base != RMAKER_COMMON_EVENT) {
        return;
    }

    if (event_id == RMAKER_MQTT_EVENT_PUBLISHED) {
        int received_msg_id = *((int*)event_data);
        if (received_msg_id != g_ota_fetch_state.expected_msg_id) {
            return;
        }

        ota_fetch_cleanup();
    }
}

esp_err_t esp_rmaker_ota_report_status_using_topics(esp_rmaker_ota_handle_t ota_handle, ota_status_t status, char *additional_info)
{
    if (!ota_handle) {
        return ESP_FAIL;
    }
    esp_rmaker_ota_t *ota = (esp_rmaker_ota_t *)ota_handle;

    char publish_payload[200];
    json_gen_str_t jstr;
    json_gen_str_start(&jstr, publish_payload, sizeof(publish_payload), NULL, NULL);
    json_gen_start_object(&jstr);
    if (ota->transient_priv) {
        json_gen_obj_set_string(&jstr, "ota_job_id", (char *)ota->transient_priv);
    } else {
        /* This will get executed only when the OTA status is being reported after a reboot, either to
         * indicate successful verification of new firmware, or to indicate that firmware was rolled back
         */
        nvs_handle handle;
        esp_err_t err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, RMAKER_OTA_NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            char job_id[64] = {0};
            /* Stored as a blob without the NULL terminator */
            size_t len = sizeof(job_id) - 1;
            if ((err = nvs_get_blob(handle, RMAKER_OTA_JOB_ID_NVS_NAME, job_id, &len)) == ESP_OK) {
                json_gen_obj_set_string(&jstr, "ota_job_id", job_id);
                nvs_erase_key(handle, RMAKER_OTA_JOB_ID_NVS_NAME);
            }
            nvs_close(handle);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Not reporting any status, since there is no Job ID available");
                return ESP_ERR_INVALID_STATE;
            }
        }
    }
    json_gen_obj_set_string(&jstr, "status", esp_rmaker_ota_status_to_string(status));
    char *network_id = esp_rmaker_get_network_id();
    if (network_id) {
        json_gen_obj_set_string(&jstr, "network_id", network_id);
    }
    json_gen_obj_set_string(&jstr, "additional_info", additional_info);
    /* Add timestamp field 'ts' */
    time_t current_time;
    time(&current_time);
    json_gen_obj_set_int(&jstr, "ts", (int)current_time);
    json_gen_end_object(&jstr);
    json_gen_str_end(&jstr);

    char publish_topic[MQTT_TOPIC_BUFFER_SIZE];
    esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic), OTASTATUS_TOPIC_SUFFIX, OTASTATUS_TOPIC_RULE);
    ESP_LOGI(TAG, "%s",publish_payload);
    esp_err_t err = esp_rmaker_mqtt_publish(publish_topic, publish_payload, strlen(publish_payload),
                        RMAKER_MQTT_QOS1, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_rmaker_mqtt_publish_data returned error %d",err);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void esp_rmaker_ota_finish_using_topics(esp_rmaker_ota_t *ota)
{
    if (ota->url) {
        free(ota->url);
        ota->url = NULL;
    }
#ifdef CONFIG_ESP_RMAKER_OTA_USE_MQTT
    if (ota->stream_id) {
        free(ota->stream_id);
        ota->stream_id = NULL;
    }
#endif
    ota->filesize = 0;
    if (ota->transient_priv) {
        free(ota->transient_priv);
        ota->transient_priv = NULL;
    }
    if (ota->metadata) {
        free(ota->metadata);
        ota->metadata = NULL;
    }
    if (ota->fw_version) {
        free(ota->fw_version);
        ota->fw_version = NULL;
    }
    if (ota->file_md5) {
        free(ota->file_md5);
        ota->file_md5 = NULL;
    }
    /* Stays in progress until the post-OTA reboot, see esp_rmaker_ota_success_reboot_sequence() */
    ota->ota_in_progress = ota->reboot_pending;
}
static void ota_url_handler(const char *topic, void *payload, size_t payload_len, void *priv_data)
{
    if (!priv_data) {
        return;
    }
    esp_rmaker_ota_handle_t ota_handle = priv_data;
    esp_rmaker_ota_t *ota = (esp_rmaker_ota_t *)ota_handle;
    /* Any otaurl message settles an outstanding fetch (a pushed job makes the fetch moot as well) */
    portENTER_CRITICAL(&s_ota_sub_lock);
    s_fetch_reply_pending = false;
    portEXIT_CRITICAL(&s_ota_sub_lock);
    if (ota->ota_in_progress) {
        ESP_LOGE(TAG, "OTA already in progress. Please try later.");
        return;
    }
    ota->ota_in_progress = true;
    /* Starting Firmware Upgrades */
    ESP_LOGI(TAG, "Upgrade Handler got:%.*s on %s topic\n", (int) payload_len, (char *)payload, topic);
    /*
       {
       "ota_job_id": "<ota_job_id>",
       "url": "<fw_url>",
       "file_md5": "<file_md5>",
       "fw_version": "<fw_version>",
       "filesize": <size_in_bytes>
       }
    */
    jparse_ctx_t jctx;
    char *url = NULL, *ota_job_id = NULL, *fw_version = NULL, *file_md5 = NULL;
#ifdef CONFIG_ESP_RMAKER_OTA_USE_MQTT
    char *stream_id = NULL;
#endif
    int ret = json_parse_start(&jctx, (char *)payload, (int) payload_len);
    if (ret != 0) {
        ESP_LOGE(TAG, "Invalid JSON received: %.*s", (int) payload_len, (char *)payload);
        esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. JSON Payload error");
        ota->ota_in_progress = false;
        return;
    }
    int len = 0;
    ret = json_obj_get_strlen(&jctx, "ota_job_id", &len);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Aborted. OTA Job ID not found in JSON");
        esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. OTA Updated ID not found in JSON");
        goto end;
    }
    len++; /* Increment for NULL character */
    ota_job_id = MEM_CALLOC_EXTRAM(1, len);
    if (!ota_job_id) {
        ESP_LOGE(TAG, "Aborted. OTA Job ID memory allocation failed");
        esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. OTA Updated ID memory allocation failed");
        goto end;
    }
    json_obj_get_string(&jctx, "ota_job_id", ota_job_id, len);
    nvs_handle handle;
    esp_err_t err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, RMAKER_OTA_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        nvs_set_blob(handle, RMAKER_OTA_JOB_ID_NVS_NAME, ota_job_id, strlen(ota_job_id));
        nvs_close(handle);
    }
    ESP_LOGI(TAG, "OTA Job ID: %s", ota_job_id);
    ota->transient_priv = ota_job_id;
    len = 0;
    ret = json_obj_get_strlen(&jctx, "url", &len);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Aborted. URL not found in JSON");
        esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. URL not found in JSON");
        goto end;
    }
    len++; /* Increment for NULL character */
    url = MEM_CALLOC_EXTRAM(1, len);
    if (!url) {
        ESP_LOGE(TAG, "Aborted. URL memory allocation failed");
        esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. URL memory allocation failed");
        goto end;
    }
    json_obj_get_string(&jctx, "url", url, len);
    ESP_LOGI(TAG, "URL: %s", url);
    len = 0;
    ret = json_obj_get_strlen(&jctx, "file_md5", &len);
    if (ret == ESP_OK) {
        len++; /* Increment for NULL character */
        file_md5 = MEM_CALLOC_EXTRAM(1, len);
        if (!file_md5) {
            ESP_LOGE(TAG, "Aborted. File MD5 memory allocation failed");
            esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. File MD5 memory allocation failed");
            goto end;
        }
        json_obj_get_string(&jctx, "file_md5", file_md5, len);
        ESP_LOGI(TAG, "File MD5: %s", file_md5);
    }
#ifdef CONFIG_ESP_RMAKER_OTA_USE_MQTT
    len = 0;
    ret = json_obj_get_strlen(&jctx, "stream_id", &len);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Aborted. Stream ID not found in JSON");
        esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. Stream ID not found in JSON");
        goto end;
    }
    len++; /* Increment for NULL character */
    stream_id = calloc(1, len);
    if (!stream_id) {
        ESP_LOGE(TAG, "Aborted. Stream ID memory allocation failed");
        esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. Stream ID memory allocation failed");
        goto end;
    }
    json_obj_get_string(&jctx, "stream_id", stream_id, len);
    ESP_LOGI(TAG, "Stream ID: %s", stream_id);
#endif
    int filesize = 0;
    json_obj_get_int(&jctx, "file_size", &filesize);
    ESP_LOGI(TAG, "File Size: %d", filesize);
    len = 0;
    ret = json_obj_get_strlen(&jctx, "fw_version", &len);
    if (ret == ESP_OK && len > 0) {
        len++; /* Increment for NULL character */
        fw_version = MEM_CALLOC_EXTRAM(1, len);
        if (!fw_version) {
            ESP_LOGE(TAG, "Aborted. Firmware version memory allocation failed");
            esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. Firmware version memory allocation failed");
            goto end;
        }
        json_obj_get_string(&jctx, "fw_version", fw_version, len);
        ESP_LOGI(TAG, "Firmware version: %s", fw_version);
    }

    int metadata_size = 0;
    char *metadata = NULL;
    ret = json_obj_get_object_strlen(&jctx, "metadata", &metadata_size);
    if (ret == ESP_OK && metadata_size > 0) {
        metadata_size++; /* Increment for NULL character */
        metadata = MEM_CALLOC_EXTRAM(1, metadata_size);
        if (!metadata) {
            ESP_LOGE(TAG, "Aborted. OTA metadata memory allocation failed");
            esp_rmaker_ota_report_status(ota_handle, OTA_STATUS_FAILED, "Aborted. OTA metadata memory allocation failed");
            goto end;
        }
        json_obj_get_object_str(&jctx, "metadata", metadata, metadata_size);
        ota->metadata = metadata;
    }

    json_parse_end(&jctx);
    if (ota->url) {
        free(ota->url);
    }
    ota->url = url;
#ifdef CONFIG_ESP_RMAKER_OTA_USE_MQTT
    ota->stream_id = stream_id;
#endif
    ota->fw_version = fw_version;
    ota->file_md5 = file_md5;
    ota->filesize = filesize;
    ota->ota_in_progress = true;
    if (esp_rmaker_work_queue_add_task(esp_rmaker_ota_common_cb, ota) != ESP_OK) {
        esp_rmaker_ota_finish_using_topics(ota);
    }
    return;
end:
    if (url) {
        free(url);
    }
#ifdef CONFIG_ESP_RMAKER_OTA_USE_MQTT
    if (stream_id) {
        free(stream_id);
    }
#endif
    if (fw_version) {
        free(fw_version);
    }
    if (file_md5) {
        free(file_md5);
    }
    esp_rmaker_ota_finish_using_topics(ota);
    json_parse_end(&jctx);
    return;
}

static esp_err_t __esp_rmaker_ota_fetch(void)
{
    /* Check if fetch already in progress */
    if (g_ota_fetch_state.fetch_in_progress) {
        ESP_LOGW(TAG, "OTA fetch already in progress. Skipping.");
        /* Returning success since OTA fetch is already in progress */
        return ESP_OK;
    }

    /* Verify MQTT connection */
    if (!esp_rmaker_is_mqtt_connected()) {
        ESP_LOGW(TAG, "MQTT not connected. Cannot fetch OTA.");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Fetching OTA details, if any.");
    esp_rmaker_node_info_t *info = esp_rmaker_node_get_info(esp_rmaker_get_node());
    if (!info) {
        ESP_LOGE(TAG, "Node info not found. Cant send otafetch request");
        return ESP_FAIL;
    }

    /* Initialize per-attempt state. retry_count is owned by
     * ota_fetch_schedule_retry() (incremented on failure) and reset by
     * ota_fetch_cleanup() on success — do not touch it here, or the
     * exponential backoff resets to 1 on every retry.
     */
    g_ota_fetch_state.expected_msg_id = -1;

    char publish_payload[150];
    json_gen_str_t jstr;
    json_gen_str_start(&jstr, publish_payload, sizeof(publish_payload), NULL, NULL);
    json_gen_start_object(&jstr);
    json_gen_obj_set_string(&jstr, "node_id", esp_rmaker_get_node_id());
    json_gen_obj_set_string(&jstr, "fw_version", info->fw_version);
    char *network_id = esp_rmaker_get_network_id();
    if (network_id) {
        json_gen_obj_set_string(&jstr, "network_id", network_id);
    }
    json_gen_end_object(&jstr);
    json_gen_str_end(&jstr);
    char publish_topic[MQTT_TOPIC_BUFFER_SIZE];
    esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic), OTAFETCH_TOPIC_SUFFIX, OTAFETCH_TOPIC_RULE);

    int msg_id = -1;
    esp_err_t err = esp_rmaker_mqtt_publish(publish_topic, publish_payload, strlen(publish_payload),
                        RMAKER_MQTT_QOS1, &msg_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA Fetch Publish Error %d", err);
        return err;
    }

    if (msg_id == -1) {
        ESP_LOGE(TAG, "Failed to get message ID for OTA fetch");
        return ESP_FAIL;
    }

    /* Track the message for enhanced delivery */
    g_ota_fetch_state.expected_msg_id = msg_id;
    g_ota_fetch_state.fetch_in_progress = true;

    /* The reply arrives on the otaurl topic. If that subscription is not known to be active yet,
     * the reply may be lost, so repeat the fetch once the subscription is acknowledged. Remember
     * when the fetch went out, so that a disconnect shortly after is treated the same way.
     */
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&s_ota_sub_lock);
    if (!s_otaurl_sub_acked) {
        s_fetch_on_ack = true;
    }
    s_fetch_reply_pending = true;
    s_fetch_sent_tick = now;
    portEXIT_CRITICAL(&s_ota_sub_lock);

    /* Register event handler for MQTT PUBLISHED event */
    err = esp_event_handler_instance_register(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_PUBLISHED,
                                            ota_fetch_mqtt_event_handler, NULL,
                                            &g_ota_fetch_state.published_handler_instance);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register MQTT PUBLISHED event handler: %s", esp_err_to_name(err));
        ota_fetch_cleanup();
        return err;
    }

    /* Create timeout timer for PUBACK confirmation */
    g_ota_fetch_state.timeout_timer = xTimerCreate("ota_timeout",
                                                   pdMS_TO_TICKS(OTA_FETCH_TIMEOUT_SECONDS * 1000),
                                                   pdFALSE, NULL, ota_fetch_timeout_timer_cb);
    if (!g_ota_fetch_state.timeout_timer) {
        ESP_LOGE(TAG, "Failed to create timeout timer");
        ota_fetch_cleanup();
        return ESP_ERR_NO_MEM;
    }

    if (xTimerStart(g_ota_fetch_state.timeout_timer, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start timeout timer");
        ota_fetch_cleanup();
        return ESP_FAIL;
    }

    return ESP_OK;
}

static void ota_fetch_schedule_retry(void)
{
    g_ota_fetch_state.retry_count++;

    /* Calculate delay with exponential backoff, but cap at maximum */
    int delay;
    if (g_ota_fetch_state.retry_count <= OTA_FETCH_MAX_RETRIES) {
        delay = OTA_FETCH_RETRY_BASE_DELAY * (1 << (g_ota_fetch_state.retry_count - 1));
        ESP_LOGI(TAG, "OTA fetch failed, retry %u in %d seconds",
                 g_ota_fetch_state.retry_count, delay);
    } else {
        /* Continue retrying at maximum interval indefinitely */
        delay = OTA_FETCH_RETRY_BASE_DELAY * (1 << (OTA_FETCH_MAX_RETRIES - 1));
        ESP_LOGI(TAG, "OTA fetch failed, persistent retry %u at max interval (%d seconds)",
                 g_ota_fetch_state.retry_count, delay);
    }

    /* Use existing delay function for retry scheduling */
    esp_err_t err = esp_rmaker_ota_fetch_with_delay(delay);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to schedule OTA retry: %s", esp_err_to_name(err));
        ota_fetch_cleanup();
    }
}

esp_err_t esp_rmaker_ota_fetch(void)
{
    esp_err_t err = __esp_rmaker_ota_fetch();

    /* If the fetch attempt failed (including publish failures), schedule retry */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "OTA fetch attempt failed: %s", esp_err_to_name(err));

        /* Reset transient publish state. retry_count is preserved so the
         * backoff in ota_fetch_schedule_retry() keeps growing across
         * consecutive publish failures.
         */
        g_ota_fetch_state.expected_msg_id = -1;
        g_ota_fetch_state.fetch_in_progress = false;

        /* Schedule retry with exponential backoff */
        ota_fetch_schedule_retry();
    }

    return err;
}

/* The fetch can block (its MQTT publish, its handler registration, and the stop of its timeout timer, which waits for
 * room in the timer command queue), so the timers that start it add it to the work queue, out of the timer's task.
 */
static void esp_rmaker_ota_fetch_work_fn(void *priv_data)
{
    esp_rmaker_ota_fetch();
}

#ifdef CONFIG_ESP_RMAKER_OTA_AUTOFETCH
static void esp_rmaker_ota_autofetch_timer_cb(TimerHandle_t xTimer)
{
    if (esp_rmaker_work_queue_add_task(esp_rmaker_ota_fetch_work_fn, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to queue OTA fetch");
    }
    /* Restart for next autofetch period */
    xTimerStart(xTimer, 0);
}
static void esp_rmaker_ota_autofetch_cleanup(void)
{
    if (ota_autofetch_timer) {
        xTimerStop(ota_autofetch_timer, portMAX_DELAY);
        xTimerDelete(ota_autofetch_timer, portMAX_DELAY);
        ota_autofetch_timer = NULL;
    }
}
#endif

/* The MQTT glue retries a rejected or dropped subscription and reports the outcome through these
 * events. A fetch sent before the otaurl subscription was acknowledged, or while the broker had
 * rejected it, gets a reply nobody receives, so repeat it once when the subscription comes up.
 * A plain reconnect re-acknowledges the subscription without a pending fetch and triggers nothing.
 */
static void ota_sub_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == RMAKER_MQTT_EVENT_DISCONNECTED) {
        /* A fetch whose reply had not arrived yet may have lost it to the disconnect; fetch again once
         * the subscription is back. Bounded by time, since "no reply yet" looks the same as "no job".
         */
        TickType_t now = xTaskGetTickCount();
        portENTER_CRITICAL(&s_ota_sub_lock);
        s_otaurl_sub_acked = false;
        if (s_fetch_reply_pending &&
                (now - s_fetch_sent_tick) < pdMS_TO_TICKS(OTA_FETCH_REPLY_WINDOW_SECONDS * 1000)) {
            s_fetch_on_ack = true;
        }
        s_fetch_reply_pending = false;
        portEXIT_CRITICAL(&s_ota_sub_lock);
        ota_fetch_abort_in_flight();
        return;
    }
    if (!data || strcmp((const char *)data, s_otaurl_topic) != 0) {
        return;
    }
    bool fetch = false;
    portENTER_CRITICAL(&s_ota_sub_lock);
    if (id == RMAKER_MQTT_EVENT_SUBSCRIBE_FAILED) {
        s_otaurl_sub_acked = false;
        s_fetch_on_ack = true;
    } else if (id == RMAKER_MQTT_EVENT_SUBSCRIBED) {
        s_otaurl_sub_acked = true;
        fetch = s_fetch_on_ack;
        s_fetch_on_ack = false;
    }
    portEXIT_CRITICAL(&s_ota_sub_lock);
    if (fetch) {
        ESP_LOGI(TAG, "otaurl subscription is active now. Fetching OTA details again.");
        esp_rmaker_ota_fetch_with_delay(RMAKER_OTA_FETCH_DELAY);
    }
}

static esp_err_t esp_rmaker_ota_subscribe(void *priv_data)
{
    if (s_otaurl_topic[0] == '\0') {
        snprintf(s_otaurl_topic, sizeof(s_otaurl_topic), "node/%s/%s", esp_rmaker_get_node_id(), OTAURL_TOPIC_SUFFIX);
    }

    /* Register before subscribing so that the acknowledgement is not missed */
    static bool sub_events_registered;
    if (!sub_events_registered) {
        esp_event_handler_register(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_SUBSCRIBED, ota_sub_event_handler, NULL);
        esp_event_handler_register(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_SUBSCRIBE_FAILED, ota_sub_event_handler, NULL);
        esp_event_handler_register(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_DISCONNECTED, ota_sub_event_handler, NULL);
        sub_events_registered = true;
    }

    ESP_LOGI(TAG, "Subscribing to: %s", s_otaurl_topic);
    /* First unsubscribe, in case there is a stale subscription */
    esp_rmaker_mqtt_unsubscribe(s_otaurl_topic);
    esp_err_t err = esp_rmaker_mqtt_subscribe(s_otaurl_topic, ota_url_handler, RMAKER_MQTT_QOS1, priv_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA URL Subscription Error %d", err);
    }
    return err;
}

#ifdef CONFIG_ESP_RMAKER_OTA_ROLLBACK_REPORT_FAILED_EARLY
/* Rollback for which the new firmware did not store the 'failed' information: it reset before
 * doing so, it does not have this feature, or it used up the retries (or was marked invalid,
 * which also uses them up). Report 'failed' for the first CONFIG_ESP_RMAKER_OTA_ROLLBACK_RETRY_COUNT
 * rollbacks of the job, and 'rejected' after that.
 */
static void esp_rmaker_ota_report_rollback(esp_rmaker_ota_t *ota)
{
    char job_id[64];
    if (esp_rmaker_ota_get_job_id(job_id, sizeof(job_id)) == ESP_OK) {
        uint32_t count = esp_rmaker_ota_advance_job_counter(job_id, RMAKER_OTA_RB_CNT_NVS_NAME,
                RMAKER_OTA_RB_JID_NVS_NAME);
        if (count <= CONFIG_ESP_RMAKER_OTA_ROLLBACK_RETRY_COUNT) {
            char info[64];
            snprintf(info, sizeof(info), "Firmware rolled back before validation (attempt %u/%d)",
                    (unsigned)count, CONFIG_ESP_RMAKER_OTA_ROLLBACK_RETRY_COUNT);
            esp_rmaker_ota_report_status((esp_rmaker_ota_handle_t )ota, OTA_STATUS_FAILED, info);
            return;
        }
        esp_rmaker_ota_clear_job_counter(RMAKER_OTA_RB_CNT_NVS_NAME, RMAKER_OTA_RB_JID_NVS_NAME);
    }
    esp_rmaker_ota_report_status((esp_rmaker_ota_handle_t )ota, OTA_STATUS_REJECTED, "Firmware rolled back");
}
#endif /* CONFIG_ESP_RMAKER_OTA_ROLLBACK_REPORT_FAILED_EARLY */

static void esp_rmaker_ota_work_fn(void *priv_data)
{
    esp_rmaker_ota_t *ota = (esp_rmaker_ota_t *)priv_data;
    /* If the firmware was rolled back, indicate that first */
    if (ota->rolled_back) {
        char *rollback_fail_job_id = NULL;
        char *rollback_fail_reason = NULL;

        /* Check if there's a failure job_id stored (from new firmware with ROLLBACK_REPORT_FAILED enabled).
         * The presence of ota_fail_jid is the primary indicator that we should report "failed" instead of "rejected".
         */
        nvs_handle nvs_handle_fail;
        esp_err_t err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, RMAKER_OTA_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle_fail);
        if (err == ESP_OK) {
            size_t job_id_len = 0;
            if (nvs_get_str(nvs_handle_fail, RMAKER_OTA_FAIL_JOB_ID_NVS_NAME, NULL, &job_id_len) == ESP_OK) {
                rollback_fail_job_id = MEM_CALLOC_EXTRAM(1, job_id_len);
                if (rollback_fail_job_id) {
                    nvs_get_str(nvs_handle_fail, RMAKER_OTA_FAIL_JOB_ID_NVS_NAME, rollback_fail_job_id, &job_id_len);
                    ESP_LOGI(TAG, "Rollback failure job_id found: %s", rollback_fail_job_id);
                }

                /* Also try to read the failure reason if available */
                size_t fail_reason_len = 0;
                if (nvs_get_str(nvs_handle_fail, RMAKER_OTA_FAIL_REASON_NVS_NAME, NULL, &fail_reason_len) == ESP_OK) {
                    rollback_fail_reason = MEM_CALLOC_EXTRAM(1, fail_reason_len);
                    if (rollback_fail_reason) {
                        nvs_get_str(nvs_handle_fail, RMAKER_OTA_FAIL_REASON_NVS_NAME, rollback_fail_reason, &fail_reason_len);
                        ESP_LOGI(TAG, "Rollback failure reason found: %s", rollback_fail_reason);
                    }
                }
            }
            nvs_close(nvs_handle_fail);
        }

        if (rollback_fail_job_id) {
            /* Report "failed" - presence of rollback_fail_job_id indicates new firmware had the feature enabled */
            ota->transient_priv = rollback_fail_job_id;
            /* Use stored reason if available, else use default */
            const char *fail_reason = rollback_fail_reason ?
                    rollback_fail_reason : "Firmware verification failed";
            esp_rmaker_ota_report_status((esp_rmaker_ota_handle_t )ota, OTA_STATUS_FAILED, (char *)fail_reason);

            /* Erase NVS keys after successful reporting */
            err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, RMAKER_OTA_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle_fail);
            if (err == ESP_OK) {
                nvs_erase_key(nvs_handle_fail, RMAKER_OTA_FAIL_JOB_ID_NVS_NAME);
                nvs_erase_key(nvs_handle_fail, RMAKER_OTA_FAIL_REASON_NVS_NAME);
                /* Also erase the main job_id key for safety, in case it wasn't erased before rollback */
                nvs_erase_key(nvs_handle_fail, RMAKER_OTA_JOB_ID_NVS_NAME);
                nvs_commit(nvs_handle_fail);
                nvs_close(nvs_handle_fail);
            }

            /* Clean up memory */
            free(rollback_fail_job_id);
            if (rollback_fail_reason) {
                free(rollback_fail_reason);
            }
            ota->transient_priv = NULL;
        } else {
#ifdef CONFIG_ESP_RMAKER_OTA_ROLLBACK_REPORT_FAILED_EARLY
            esp_rmaker_ota_report_rollback(ota);
#else
            esp_rmaker_ota_report_status((esp_rmaker_ota_handle_t )ota, OTA_STATUS_REJECTED, "Firmware rolled back");
#endif
        }
        ota->rolled_back = false;
    }
    esp_rmaker_ota_subscribe(priv_data);
#ifdef CONFIG_ESP_RMAKER_OTA_AUTOFETCH
    if (ota->ota_in_progress != true) {
        if (esp_rmaker_ota_fetch_with_delay(RMAKER_OTA_FETCH_DELAY) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create OTA Fetch timer.");
        }
    }
    if (OTA_AUTOFETCH_PERIOD > 0) {
        /* Clean up any existing timer first */
        esp_rmaker_ota_autofetch_cleanup();

        ota_autofetch_timer = xTimerCreate("ota_autofetch_tm",
                                         OTA_AUTOFETCH_PERIOD_TICKS,
                                         pdFALSE, NULL, esp_rmaker_ota_autofetch_timer_cb);
        if (ota_autofetch_timer == NULL) {
            ESP_LOGE(TAG, "Failed to create OTA Autofetch timer");
        } else {
            xTimerStart(ota_autofetch_timer, 0);
        }
    }
#endif /* CONFIG_ESP_RMAKER_OTA_AUTOFETCH */
}

/* Event handler to queue OTA work function after RainMaker is started */
static void esp_rmaker_ota_started_handler(void* arg, esp_event_base_t event_base,
                                           int32_t event_id, void* event_data)
{
    esp_rmaker_ota_t *ota = (esp_rmaker_ota_t *)arg;
    if (event_base == RMAKER_EVENT && event_id == RMAKER_EVENT_STARTED) {
        esp_event_handler_unregister(RMAKER_EVENT, RMAKER_EVENT_STARTED,
                                     &esp_rmaker_ota_started_handler);
        if (esp_rmaker_work_queue_add_task(esp_rmaker_ota_work_fn, ota) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to queue OTA work function");
        }
    }
}

/* Enable the ESP RainMaker specific OTA */
esp_err_t esp_rmaker_ota_enable_using_topics(esp_rmaker_ota_t *ota)
{
    /* Register event handler to queue OTA work after RainMaker is started.
     * This ensures OTA subscriptions happen only after node config is published.
     */
    esp_err_t err = esp_event_handler_register(RMAKER_EVENT, RMAKER_EVENT_STARTED,
                                               &esp_rmaker_ota_started_handler, ota);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "OTA enabled with Topics");
    }
    return err;
}

static void esp_rmaker_ota_fetch_timer_cb(TimerHandle_t xTimer)
{
    if (esp_rmaker_work_queue_add_task(esp_rmaker_ota_fetch_work_fn, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to queue OTA fetch");
        if (xTimerStart(xTimer, 0) == pdPASS) {
            return;
        }
    }
    xTimerDelete(xTimer, 0);
}

esp_err_t esp_rmaker_ota_fetch_with_delay(int time)
{
    /* Compute seconds -> ticks in 64-bit. We deliberately do not use
     * pdMS_TO_TICKS() here: it casts the input to TickType_t (uint32_t)
     * internally and does the multiply in 32-bit, so widening the input
     * on the outside has no effect. Doing the multiply directly in
     * uint64_t keeps it safe for any int input (matches the autofetch
     * period handling).
     */
    TickType_t timer_ticks_to_wait = (TickType_t)((uint64_t)time * configTICK_RATE_HZ);
    TimerHandle_t timer = xTimerCreate(NULL, timer_ticks_to_wait, pdFALSE, NULL, esp_rmaker_ota_fetch_timer_cb);
    if (timer == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTimerStart(timer, 0) != pdPASS) {
        xTimerDelete(timer, 0);
        return ESP_FAIL;
    }
    return ESP_OK;
}

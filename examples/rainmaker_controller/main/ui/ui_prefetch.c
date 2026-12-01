#include "ui_prefetch.h"
#include "screen_welcome.h"

#include "lvgl.h"

#include "rmaker_data.h"
#include "app_user_api_ready.h"
#include "bsp/m5stack_tab5.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_rmaker_auth_service.h"
#include "esp_rmaker_common_events.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ui_prefetch";

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_homes_sem;
static rmaker_home_t *s_homes;
static size_t s_homes_count;
static bool s_homes_ready;
static bool s_running;
static bool s_again;
static volatile bool s_homes_ok;
static volatile int s_homes_fetched = -1;
static bool s_cloud_hooked;

static char *dup_str(const char *s)
{
    return (s && s[0]) ? strdup(s) : (s ? strdup("") : NULL);
}

static char **dup_ids(char **src, size_t n)
{
    if (!n || !src) return NULL;
    char **out = calloc(n, sizeof(*out));
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        if (!src[i]) continue;
        out[i] = strdup(src[i]);
        if (!out[i]) {
            for (size_t j = 0; j < i; j++) free(out[j]);
            free(out);
            return NULL;
        }
    }
    return out;
}

static rmaker_home_t *dup_homes(const rmaker_home_t *src, size_t count)
{
    if (!count || !src) return NULL;
    rmaker_home_t *out = calloc(count, sizeof(*out));
    if (!out) return NULL;
    for (size_t i = 0; i < count; i++) {
        out[i].id = dup_str(src[i].id);
        out[i].name = dup_str(src[i].name);
        out[i].is_home = src[i].is_home;
        out[i].node_ids_count = src[i].node_ids_count;
        out[i].node_ids = dup_ids(src[i].node_ids, src[i].node_ids_count);
        if (src[i].node_ids_count && !out[i].node_ids) {
            rmaker_home_array_free(out, i + 1);
            return NULL;
        }
        out[i].rooms_count = src[i].rooms_count;
        if (!src[i].rooms_count) continue;
        out[i].rooms = calloc(src[i].rooms_count, sizeof(rmaker_room_t));
        if (!out[i].rooms) {
            rmaker_home_array_free(out, i + 1);
            return NULL;
        }
        for (size_t r = 0; r < src[i].rooms_count; r++) {
            out[i].rooms[r].id = dup_str(src[i].rooms[r].id);
            out[i].rooms[r].name = dup_str(src[i].rooms[r].name);
            out[i].rooms[r].node_ids_count = src[i].rooms[r].node_ids_count;
            out[i].rooms[r].node_ids = dup_ids(src[i].rooms[r].node_ids,
                                               src[i].rooms[r].node_ids_count);
            if (src[i].rooms[r].node_ids_count && !out[i].rooms[r].node_ids) {
                rmaker_home_array_free(out, i + 1);
                return NULL;
            }
        }
    }
    return out;
}

static void store_locked(const rmaker_home_t *homes, size_t count)
{
    rmaker_home_t *copy = dup_homes(homes, count);
    if (count && homes && !copy) return;
    if (s_homes) rmaker_home_array_free(s_homes, s_homes_count);
    s_homes = copy;
    s_homes_count = count;
    s_homes_ready = true;
}

void ui_homes_store(const rmaker_home_t *homes, size_t count)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    store_locked(homes, count);
    xSemaphoreGive(s_lock);
}

bool ui_homes_copy(rmaker_home_t **out, size_t *count)
{
    if (!out || !count || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ready = s_homes_ready;
    if (ready) {
        *count = s_homes_count;
        *out = dup_homes(s_homes, s_homes_count);
        if (s_homes_count && !(*out)) ready = false;
    }
    xSemaphoreGive(s_lock);
    return ready;
}

static void apply_deferred(lv_timer_t *t)
{
    if (t) lv_timer_delete(t);
    if (ui_welcome_is_active()) {
        lv_timer_t *again = lv_timer_create(apply_deferred, 500, NULL);
        if (again) lv_timer_set_repeat_count(again, 1);
        return;
    }
    ui_devices_apply_prefetch();
    ui_control_apply_prefetch();
    ui_settings_apply_prefetch();
    ui_manage_apply_prefetch();
}

static void apply_async(void *unused)
{
    (void)unused;
    apply_deferred(NULL);
}

static void on_prefetch_homes(rmaker_home_t *homes, size_t count, esp_err_t err, void *user)
{
    (void)user;
    if (err == ESP_OK) {
        ui_homes_store(homes, count);
        s_homes_fetched = (int)count;
        s_homes_ok = true;
        ESP_LOGI(TAG, "homes %u", (unsigned)count);
        bsp_display_lock(0);
        lv_async_call(apply_async, NULL);
        bsp_display_unlock();
    } else {
        s_homes_ok = false;
        s_homes_fetched = -1;
        ESP_LOGW(TAG, "homes fetch 0x%x", (unsigned)err);
    }
    if (homes) rmaker_home_array_free(homes, count);
    if (s_homes_sem) xSemaphoreGive(s_homes_sem);
}

static void prefetch_task(void *unused)
{
    (void)unused;
    int attempts = 0;
    do {
        s_again = false;
        bool ready = false;
        for (int i = 0; i < 30; i++) {
            if (app_user_api_ensure_ready() == ESP_OK) {
                ready = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (!ready) {
            ESP_LOGW(TAG, "user api not ready");
            if (attempts++ < 5) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                s_again = true;
            }
            continue;
        }

        /* Same pair the Reload button sends: every node, then the
         * home/room list. The worker runs the node fetch first, so the
         * homes callback means both have landed. */
        s_homes_ok = false;
        while (xSemaphoreTake(s_homes_sem, 0) == pdTRUE) {
        }
        if (rmaker_data_get_scope() != RMAKER_DATA_SCOPE_ALL_DEVICES) {
            rmaker_data_set_scope(RMAKER_DATA_SCOPE_ALL_DEVICES, NULL, NULL, NULL, NULL);
        }
        rmaker_data_request_full_refresh();
        rmaker_data_request_homes_list_fetch(on_prefetch_homes, NULL);
        if (xSemaphoreTake(s_homes_sem, pdMS_TO_TICKS(45000)) != pdTRUE) {
            ESP_LOGW(TAG, "homes wait timed out");
        }
        /* Node cache is filled before the homes callback returns, so the
         * schedule GET has device ids to walk. */
        ui_schedules_prefetch();
        /* An empty list on the first tries is usually "login not finished",
         * not a home with no groups. Stop once a later pass stays empty. */
        bool empty = s_homes_ok && s_homes_fetched == 0;
        int limit = empty ? 2 : 5;
        if ((!s_homes_ok || empty) && attempts++ < limit) {
            ESP_LOGW(TAG, "reload retry %d", attempts);
            vTaskDelay(pdMS_TO_TICKS(3000));
            s_again = true;
        }
    } while (s_again);

    s_running = false;
    vTaskDelete(NULL);
}

static void on_cloud_ready(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == RMAKER_AUTH_SERVICE_EVENT && id == RMAKER_AUTH_SERVICE_EVENT_TOKEN_RECEIVED) {
        ESP_LOGI(TAG, "token ready, reload");
        ui_prefetch_kick();
    }
}

void ui_prefetch_kick(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_homes_sem) s_homes_sem = xSemaphoreCreateBinary();
    if (!s_lock || !s_homes_sem) return;
    if (!s_cloud_hooked) {
        if (esp_event_handler_register(RMAKER_AUTH_SERVICE_EVENT,
                                       RMAKER_AUTH_SERVICE_EVENT_TOKEN_RECEIVED,
                                       on_cloud_ready, NULL) == ESP_OK) {
            s_cloud_hooked = true;
        }
    }
    if (s_running) {
        s_again = true;
        return;
    }
    s_running = true;
    if (xTaskCreate(prefetch_task, "ui_prefetch", 4096, NULL, 3, NULL) != pdPASS) {
        s_running = false;
        ESP_LOGE(TAG, "task create failed");
    } else {
        ESP_LOGI(TAG, "prefetch");
    }
}

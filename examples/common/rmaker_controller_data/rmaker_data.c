/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RainMaker controller data layer: cache + worker + write coalescing on top
 * of rmaker_node_model + rainmaker_cli_handler. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cJSON.h>
#include <esp_log.h>
#include <nvs.h>

#include "rmaker_data.h"
#include "rmaker_node_model.h"
#include "rmaker_group_model.h"
#include "app_rmaker_user_helper_api.h"
#include "rmaker_user_api_auto_init.h"
#include "rainmaker_cli_handler.h"
static const char *TAG = "rmaker_data";

/* The worker draws from two bins: a single "refresh pending" flag and a
 * bounded array of pending SET writes coalesced by (node, device, param).
 *
 * Coalescing matters when the user drags a slider — every value change
 * fires a set_param, but cloud round-trips are ~2 s, so without coalescing
 * the queue stuffs up and the bulb settles seconds after release. With
 * coalescing, repeated writes to the same key just overwrite the in-flight
 * value; only one HTTP call lands per (node, device, param) per round-trip.
 *
 * A counting semaphore (s_pending_count) tells the worker how many work
 * units are waiting; a mutex (s_pending_lock) guards the array and the
 * refresh flag. Invariant: every successful add increments the semaphore
 * by exactly one; coalesce / eviction does NOT change it; the worker
 * decrements once per pop. */

#define PENDING_SETS_CAPACITY 16

typedef struct {
    char    *node_id;
    char    *device_name;
    char    *param_name;
    char    *value_json;
    uint32_t enqueue_tick;
} pending_set_t;

typedef struct {
    char *node_id;
    char *device_name;
    char *param_name;
    char *value_json;
} job_t;

/* ---- Module state ----------------------------------------------------- */

static SemaphoreHandle_t      s_lock          = NULL;
static SemaphoreHandle_t      s_pending_lock  = NULL;
static SemaphoreHandle_t      s_pending_count = NULL;
static pending_set_t          s_pending_sets[PENDING_SETS_CAPACITY];
static size_t                 s_pending_sets_count = 0;
/* Two refresh modes: lightweight (params + status only, merged into the
 * existing cache) and full (rebuild via node_details=true). full_pending
 * takes priority — if both are set when the worker wakes, it does the
 * full refresh and clears both flags. */
static bool                   s_refresh_pending     = false;
static bool                   s_full_refresh_pending = false;
static TaskHandle_t           s_worker      = NULL;
static rmaker_data_state_t    s_state       = RMAKER_DATA_STATE_INIT;
static rmaker_data_schedules_fn_t s_schedules_fn = NULL;
static rmaker_node_t         *s_nodes       = NULL;
static size_t                 s_nodes_count = 0;
/* Active scope state — guarded by s_lock alongside the node cache.
 * s_home is populated only in HOME scope (single-element heap struct).
 * The *_name strings are captured at set_scope time for status-bar /
 * breadcrumb display; the data layer never depends on them itself. */
static rmaker_data_scope_t    s_scope             = RMAKER_DATA_SCOPE_ALL_DEVICES;
static char                  *s_scope_home_id     = NULL;
static char                  *s_scope_home_name   = NULL;
static char                  *s_scope_room_id     = NULL;
static char                  *s_scope_room_name   = NULL;
static rmaker_home_t         *s_home              = NULL;
static rmaker_data_set_params_fn s_set_params_fn  = NULL;

/* NVS-backed scope persistence so the controller comes up in the same
 * view the user left it in. */
static const char            *NVS_NAMESPACE       = "ui";
static const char            *NVS_KEY_SCOPE       = "view_scope";
static const char            *NVS_KEY_HOME_ID     = "view_home";
static const char            *NVS_KEY_HOME_NAME   = "view_hname";
static const char            *NVS_KEY_ROOM_ID     = "view_room";
static const char            *NVS_KEY_ROOM_NAME   = "view_rname";

/* One-shot homes-list job. Posted by rmaker_data_request_homes_list_fetch
 * and serviced by the worker between refreshes / set-param jobs. Ownership
 * of the result transfers to the callback on success. */
static rmaker_data_homes_cb_t s_homes_cb        = NULL;
static void                  *s_homes_cb_user   = NULL;
static bool                   s_homes_pending   = false;

/* One-shot "every node in the account" fetch for the group member
 * picker. Does not replace the scope cache. */
static rmaker_data_nodes_cb_t s_nodes_cb        = NULL;
static void                  *s_nodes_cb_user   = NULL;
static bool                   s_nodes_pending   = false;

/* One in-flight group create / membership edit. A second request while
 * this is set is rejected with ESP_ERR_INVALID_STATE. */
static bool                    s_group_pending  = false;
static rmaker_group_job_kind_t s_group_kind     = 0;
static char                   *s_group_id       = NULL;
static char                   *s_group_payload  = NULL;
static rmaker_data_group_cb_t  s_group_cb       = NULL;
static void                   *s_group_user     = NULL;

/* Bounded FIFO of multi-node set_params payloads. Each slot is a
 * pre-built JSON array body; the worker drains them one PUT per slot
 * in order. The cap limits "scene with too many hosts" fan-out — at
 * 25 nodes per PUT (cloud limit) this lets a single scene span up to
 * MULTI_QUEUE_CAP * 25 = 200 nodes. A queued chunk is dropped
 * (oldest first) on overflow rather than partially executing. */
#define MULTI_QUEUE_CAP                  8
static char                  *s_pending_multi[MULTI_QUEUE_CAP];
static size_t                 s_pending_multi_count = 0;

static rmaker_data_change_cb_t s_change_cb       = NULL;
static void                   *s_change_userdata = NULL;
static rmaker_data_marshal_fn  s_marshaller      = NULL;
static rmaker_data_pre_fetch_fn s_pre_fetch      = NULL;
static bool                    s_pre_fetch_done  = false;

/* ---- Subscriber dispatch --------------------------------------------- */

/* Default marshaller: call the subscriber synchronously on whichever task
 * notify() ran on (the worker task today). UI consumers replace this with
 * a marshaller that hops to their UI task. */
static void default_marshaller(rmaker_data_change_cb_t cb, void *user_data)
{
    cb(user_data);
}

static void notify(void)
{
    if (!s_change_cb) return;
    rmaker_data_marshal_fn fn = s_marshaller ? s_marshaller : default_marshaller;
    fn(s_change_cb, s_change_userdata);
}

void rmaker_data_notify_changed(void)
{
    notify();
}

/* ---- Cache lifecycle ------------------------------------------------- */

static void free_all_nodes_locked(void)
{
    rmaker_node_array_free(s_nodes, s_nodes_count);
    s_nodes = NULL;
    s_nodes_count = 0;
}

static void free_home_locked(void)
{
    if (!s_home) return;
    rmaker_home_array_free(s_home, 1);
    s_home = NULL;
}

/* ---- Scope persistence ---------------------------------------------- */

static void scope_load_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    uint8_t v = 0;
    if (nvs_get_u8(h, NVS_KEY_SCOPE, &v) == ESP_OK && v <= RMAKER_DATA_SCOPE_ROOM) {
        s_scope = (rmaker_data_scope_t)v;
    }
    /* Read scope-dependent IDs. nvs_get_str returns ESP_ERR_NVS_NOT_FOUND
     * when missing, which we treat as a silent fallback to ALL_DEVICES. */
    size_t sz = 0;
    if (nvs_get_str(h, NVS_KEY_HOME_ID, NULL, &sz) == ESP_OK && sz > 0) {
        s_scope_home_id = malloc(sz);
        if (s_scope_home_id) nvs_get_str(h, NVS_KEY_HOME_ID, s_scope_home_id, &sz);
    }
    sz = 0;
    if (nvs_get_str(h, NVS_KEY_HOME_NAME, NULL, &sz) == ESP_OK && sz > 0) {
        s_scope_home_name = malloc(sz);
        if (s_scope_home_name) nvs_get_str(h, NVS_KEY_HOME_NAME, s_scope_home_name, &sz);
    }
    sz = 0;
    if (nvs_get_str(h, NVS_KEY_ROOM_ID, NULL, &sz) == ESP_OK && sz > 0) {
        s_scope_room_id = malloc(sz);
        if (s_scope_room_id) nvs_get_str(h, NVS_KEY_ROOM_ID, s_scope_room_id, &sz);
    }
    sz = 0;
    if (nvs_get_str(h, NVS_KEY_ROOM_NAME, NULL, &sz) == ESP_OK && sz > 0) {
        s_scope_room_name = malloc(sz);
        if (s_scope_room_name) nvs_get_str(h, NVS_KEY_ROOM_NAME, s_scope_room_name, &sz);
    }
    nvs_close(h);

    /* Self-heal — the saved scope only makes sense if the corresponding
     * IDs are present. Roll back to a safe state otherwise. */
    if (s_scope == RMAKER_DATA_SCOPE_HOME && !s_scope_home_id) {
        s_scope = RMAKER_DATA_SCOPE_ALL_DEVICES;
    } else if (s_scope == RMAKER_DATA_SCOPE_ROOM && (!s_scope_home_id || !s_scope_room_id)) {
        s_scope = s_scope_home_id ? RMAKER_DATA_SCOPE_HOME : RMAKER_DATA_SCOPE_ALL_DEVICES;
    }
    ESP_LOGI(TAG, "scope loaded: %d home=%s room=%s",
             (int)s_scope,
             s_scope_home_id ? s_scope_home_id : "-",
             s_scope_room_id ? s_scope_room_id : "-");
}

static void scope_save_to_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY_SCOPE, (uint8_t)s_scope);
    if (s_scope_home_id)   nvs_set_str(h, NVS_KEY_HOME_ID,   s_scope_home_id);
    else                   nvs_erase_key(h, NVS_KEY_HOME_ID);
    if (s_scope_home_name) nvs_set_str(h, NVS_KEY_HOME_NAME, s_scope_home_name);
    else                   nvs_erase_key(h, NVS_KEY_HOME_NAME);
    if (s_scope_room_id)   nvs_set_str(h, NVS_KEY_ROOM_ID,   s_scope_room_id);
    else                   nvs_erase_key(h, NVS_KEY_ROOM_ID);
    if (s_scope_room_name) nvs_set_str(h, NVS_KEY_ROOM_NAME, s_scope_room_name);
    else                   nvs_erase_key(h, NVS_KEY_ROOM_NAME);
    nvs_commit(h);
    nvs_close(h);
}

/* ---- Workers --------------------------------------------------------- */

/* Init the User-API client lazily via the shared rmaker_user_api helper.
 * Other modules (e.g. user_profile) may have already initialised it on
 * MQTT_CONNECTED — this helper is idempotent across modules so we don't
 * hit ESP_ERR_INVALID_STATE from app_rmaker_user_api_init's "already
 * initialised" check. Returns false if no token is cached yet. */
static bool ensure_api_inited(void)
{
    return rmaker_user_api_ensure_initialized() == ESP_OK;
}

/* Run the registered pre-fetch hook (if any) on this worker task. Kept
 * separate so the lightweight and full paths share the gate without
 * duplicating the call site. */
static void run_pre_fetch_hook_once(void)
{
    if (!s_pre_fetch || s_pre_fetch_done) return;
    esp_err_t pf_err = s_pre_fetch();
    if (pf_err == ESP_OK) {
        s_pre_fetch_done = true;
    } else {
        ESP_LOGW(TAG, "pre_fetch hook failed: 0x%x — proceeding with node fetch anyway",
                 (unsigned)pf_err);
    }
}

static void do_full_refresh(void)
{
    if (!ensure_api_inited()) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state = RMAKER_DATA_STATE_NO_TOKEN;
        xSemaphoreGive(s_lock);
        notify();
        return;
    }

    run_pre_fetch_hook_once();

    /* Snapshot the scope under the lock. Any concurrent set_scope() will
     * see s_state==FETCHING and queue another full refresh; we'll honour
     * the latest scope on that next pass. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state = RMAKER_DATA_STATE_FETCHING;
    rmaker_data_scope_t scope = s_scope;
    char *home_id = s_scope_home_id ? strdup(s_scope_home_id) : NULL;
    char *room_id = s_scope_room_id ? strdup(s_scope_room_id) : NULL;
    xSemaphoreGive(s_lock);
    notify();

    rmaker_node_t *new_nodes = NULL;
    size_t         new_count = 0;
    rmaker_home_t *new_home  = NULL;     /* HOME scope only */
    esp_err_t err = ESP_FAIL;

    switch (scope) {
    case RMAKER_DATA_SCOPE_HOME:
        if (!home_id) { err = ESP_ERR_INVALID_STATE; break; }
        err = rmaker_home_fetch_with_nodes(home_id, &new_home, &new_nodes, &new_count);
        break;
    case RMAKER_DATA_SCOPE_ROOM:
        if (!room_id) { err = ESP_ERR_INVALID_STATE; break; }
        err = rmaker_room_fetch_with_nodes(room_id, &new_nodes, &new_count);
        break;
    case RMAKER_DATA_SCOPE_ALL_DEVICES:
    default:
        err = rmaker_node_fetch_all(&new_nodes, &new_count);
        break;
    }
    free(home_id);
    free(room_id);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (err == ESP_OK) {
        free_all_nodes_locked();
        free_home_locked();
        s_nodes       = new_nodes;
        s_nodes_count = new_count;
        s_home        = new_home;          /* may be NULL (non-HOME scope) */
        s_state       = RMAKER_DATA_STATE_READY;
    } else {
        s_state = RMAKER_DATA_STATE_ERROR;
        /* Don't drop the prior cache on a transient error; keep showing
         * it. Free the partially-constructed home if the fetcher
         * managed to return one before erroring out. */
        if (new_home) rmaker_home_array_free(new_home, 1);
    }
    xSemaphoreGive(s_lock);
    notify();
    ESP_LOGI(TAG, "full refresh (scope=%d): %s, %u nodes",
             (int)scope, err == ESP_OK ? "ok" : "FAILED", (unsigned)new_count);
}

/* Lightweight refresh: pull params + connectivity, merge into the
 * existing typed cache. Falls through to a full fetch when the cache is
 * empty (first call after boot) so the first invocation always
 * populates. */
static void do_light_refresh(void)
{
    if (!ensure_api_inited()) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state = RMAKER_DATA_STATE_NO_TOKEN;
        xSemaphoreGive(s_lock);
        notify();
        return;
    }

    bool cache_empty;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cache_empty = (s_nodes_count == 0);
    xSemaphoreGive(s_lock);

    if (cache_empty) {
        ESP_LOGI(TAG, "light refresh: cache empty, falling through to full fetch");
        do_full_refresh();
        return;
    }

    run_pre_fetch_hook_once();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state = RMAKER_DATA_STATE_FETCHING;
    xSemaphoreGive(s_lock);
    notify();

    /* Hold the lock across the network call: we're mutating the cache in
     * place and the UI can read at any time. The User-API client itself
     * is already serialised on this worker task. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = rmaker_node_apply_status_params(s_nodes, s_nodes_count);
    s_state = (err == ESP_OK) ? RMAKER_DATA_STATE_READY : RMAKER_DATA_STATE_ERROR;
    size_t snapshot_count = s_nodes_count;
    xSemaphoreGive(s_lock);
    notify();
    ESP_LOGI(TAG, "light refresh: %s, %u nodes",
             err == ESP_OK ? "ok" : "FAILED", (unsigned)snapshot_count);
}

/* Optimistic local patch of the cache for a writable param. */
static void patch_cache_param(const char *node_id, const char *device_name,
                              const char *param_name, const char *value_json)
{
    cJSON *v = cJSON_Parse(value_json);
    if (!v) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_nodes_count; i++) {
        if (strcmp(s_nodes[i].id, node_id) != 0) continue;
        for (size_t d = 0; d < s_nodes[i].devices_count; d++) {
            rmaker_device_t *dev = &s_nodes[i].devices[d];
            if (strcmp(dev->name, device_name) != 0) continue;
            for (size_t p = 0; p < dev->params_count; p++) {
                rmaker_param_t *param = &dev->params[p];
                if (strcmp(param->name, param_name) != 0) continue;
                switch (param->dtype) {
                case RMAKER_PARAM_BOOL:
                    if (cJSON_IsBool(v))   param->value.b = cJSON_IsTrue(v);
                    break;
                case RMAKER_PARAM_INT:
                    if (cJSON_IsNumber(v)) param->value.i = (int32_t)v->valuedouble;
                    break;
                case RMAKER_PARAM_FLOAT:
                    if (cJSON_IsNumber(v)) param->value.f = (float)v->valuedouble;
                    break;
                case RMAKER_PARAM_STRING:
                    if (cJSON_IsString(v) && v->valuestring) {
                        free(param->value.s);
                        param->value.s = strdup(v->valuestring);
                    }
                    break;
                default:
                    break;
                }
                break;
            }
            break;
        }
        break;
    }
    xSemaphoreGive(s_lock);
    cJSON_Delete(v);
}

static void do_set_param(job_t *job)
{
    if (!ensure_api_inited()) {
        ESP_LOGW(TAG, "set_param dropped: User-API not init yet");
        return;
    }

    /* Build payload: {"<device>":{"<param>":<value>}} */
    char *payload = NULL;
    int   payload_len = asprintf(&payload, "{\"%s\":{\"%s\":%s}}",
                                 job->device_name, job->param_name, job->value_json);
    if (payload_len < 0 || !payload) {
        ESP_LOGE(TAG, "asprintf failed");
        return;
    }

    /* Optimistic local update so the UI feels snappy. */
    patch_cache_param(job->node_id, job->device_name, job->param_name, job->value_json);
    notify();

    char *resp = NULL;
    esp_err_t ret = s_set_params_fn
                    ? s_set_params_fn(job->node_id, payload, &resp)
                    : rainmaker_cli_handler_set_node_params(job->node_id, payload, &resp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "set_node_params failed: 0x%x; reverting via refresh", (unsigned)ret);
        free(payload);
        free(resp);
        do_light_refresh();
        return;
    }
    free(payload);
    free(resp);
    ESP_LOGI(TAG, "set_param ok: node=%s %s.%s=%s",
             job->node_id, job->device_name, job->param_name, job->value_json);
}

/* Caller MUST hold s_pending_lock. Ownership of the four heap strings
 * transfers to the returned job_t; caller frees. */
static bool pop_pending_set_locked(job_t *out)
{
    if (s_pending_sets_count == 0) return false;
    pending_set_t *p = &s_pending_sets[0];
    out->node_id     = p->node_id;
    out->device_name = p->device_name;
    out->param_name  = p->param_name;
    out->value_json  = p->value_json;

    for (size_t i = 0; i + 1 < s_pending_sets_count; i++) {
        s_pending_sets[i] = s_pending_sets[i + 1];
    }
    memset(&s_pending_sets[s_pending_sets_count - 1], 0, sizeof(pending_set_t));
    s_pending_sets_count--;
    return true;
}

static void worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Block until either a refresh is requested or a set is enqueued.
         * s_pending_count is signaled exactly once per work unit (new set
         * enqueue or first-time refresh request) — coalescing replacements
         * and slot-evictions deliberately don't bump it, so the count stays
         * in lockstep with what the worker actually has to do. */
        xSemaphoreTake(s_pending_count, portMAX_DELAY);

        bool  full_refresh   = false;
        bool  light_refresh  = false;
        bool  homes_fetch    = false;
        bool  nodes_fetch    = false;
        bool  group_job      = false;
        bool  multi_set      = false;
        char *multi_payload  = NULL;
        rmaker_group_job_kind_t group_kind = 0;
        char *group_id       = NULL;
        char *group_payload  = NULL;
        rmaker_data_group_cb_t group_cb = NULL;
        void *group_user     = NULL;
        job_t job            = {0};
        bool  have_set       = false;

        xSemaphoreTake(s_pending_lock, portMAX_DELAY);
        if (s_full_refresh_pending) {
            /* Full takes priority. Clear the lightweight flag so we don't
             * also do a redundant merge afterwards. */
            s_full_refresh_pending = false;
            s_refresh_pending      = false;
            full_refresh           = true;
        } else if (s_refresh_pending) {
            s_refresh_pending = false;
            light_refresh     = true;
        } else if (s_pending_multi_count > 0) {
            multi_payload = s_pending_multi[0];
            for (size_t i = 0; i + 1 < s_pending_multi_count; i++) {
                s_pending_multi[i] = s_pending_multi[i + 1];
            }
            s_pending_multi[s_pending_multi_count - 1] = NULL;
            s_pending_multi_count--;
            multi_set = true;
        } else if (s_homes_pending) {
            s_homes_pending = false;
            homes_fetch     = true;
        } else if (s_group_pending) {
            s_group_pending = false;
            group_job       = true;
            group_kind      = s_group_kind;
            group_id        = s_group_id;
            group_payload   = s_group_payload;
            group_cb        = s_group_cb;
            group_user      = s_group_user;
            s_group_id      = NULL;
            s_group_payload = NULL;
            s_group_cb      = NULL;
            s_group_user    = NULL;
        } else if (s_nodes_pending) {
            s_nodes_pending = false;
            nodes_fetch     = true;
        } else if (s_pending_sets_count > 0) {
            have_set = pop_pending_set_locked(&job);
        }
        xSemaphoreGive(s_pending_lock);

        if (full_refresh) {
            do_full_refresh();
        } else if (light_refresh) {
            do_light_refresh();
        } else if (multi_set) {
            if (ensure_api_inited() && multi_payload) {
                char *resp = NULL;
                /* node_id=NULL routes to PUT /user/nodes/params with
                 * the array body. */
                esp_err_t ret = s_set_params_fn
                                ? s_set_params_fn(NULL, multi_payload, &resp)
                                : rainmaker_cli_handler_set_node_params(NULL, multi_payload, &resp);
                if (ret != ESP_OK) {
                    ESP_LOGE(TAG, "multi set_params failed: 0x%x — queuing refresh",
                             (unsigned)ret);
                    /* Re-fetch values so the cache stays consistent
                     * with whatever actually happened on the cloud. */
                    rmaker_data_request_refresh();
                } else {
                    ESP_LOGI(TAG, "multi set_params ok");
                }
                free(resp);
            }
            free(multi_payload);
        } else if (homes_fetch) {
            rmaker_home_t *homes = NULL;
            size_t         count = 0;
            esp_err_t      err   = ESP_ERR_INVALID_STATE;
            if (ensure_api_inited()) {
                err = rmaker_home_fetch_all(&homes, &count);
            }
            /* If another homes request arrived while this fetch ran,
             * keep its callback and drop this result. The queued fetch
             * delivers the newer list. */
            xSemaphoreTake(s_pending_lock, portMAX_DELAY);
            rmaker_data_homes_cb_t cb = NULL;
            void *cb_user             = NULL;
            if (s_homes_pending) {
                if (homes) {
                    rmaker_home_array_free(homes, count);
                    homes = NULL;
                }
            } else {
                cb              = s_homes_cb;
                cb_user         = s_homes_cb_user;
                s_homes_cb      = NULL;
                s_homes_cb_user = NULL;
            }
            xSemaphoreGive(s_pending_lock);
            if (cb) {
                cb(homes, count, err, cb_user);
            } else if (homes) {
                rmaker_home_array_free(homes, count);
            }
        } else if (group_job) {
            char *resp = NULL;
            esp_err_t err = ESP_ERR_INVALID_STATE;
            if (ensure_api_inited()) {
                if (group_kind == RMAKER_GROUP_JOB_CREATE && group_payload) {
                    err = app_rmaker_user_helper_api_create_group(group_payload, &resp);
                } else if (group_kind == RMAKER_GROUP_JOB_DELETE && group_id) {
                    err = app_rmaker_user_helper_api_delete_group(group_id, &resp);
                } else if (group_kind == RMAKER_GROUP_JOB_OPERATE && group_id && group_payload) {
                    err = app_rmaker_user_helper_api_operate_node_to_group(group_id, group_payload, &resp);
                }
            }
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "group job %d failed: 0x%x %s",
                         (int)group_kind, (unsigned)err, resp ? resp : "");
            } else {
                ESP_LOGI(TAG, "group job %d ok", (int)group_kind);
            }
            if (group_cb) group_cb(err, resp, group_user);
            free(resp);
            free(group_id);
            free(group_payload);
        } else if (nodes_fetch) {
            rmaker_node_t *nodes = NULL;
            size_t         count = 0;
            esp_err_t      err   = ESP_ERR_INVALID_STATE;
            if (ensure_api_inited()) {
                err = rmaker_node_fetch_all(&nodes, &count);
            }
            xSemaphoreTake(s_pending_lock, portMAX_DELAY);
            rmaker_data_nodes_cb_t cb = s_nodes_cb;
            void *cb_user             = s_nodes_cb_user;
            s_nodes_cb      = NULL;
            s_nodes_cb_user = NULL;
            xSemaphoreGive(s_pending_lock);
            if (cb) {
                cb(nodes, count, err, cb_user);
            } else if (nodes) {
                rmaker_node_array_free(nodes, count);
            }
        } else if (have_set) {
            do_set_param(&job);
            free(job.node_id);
            free(job.device_name);
            free(job.param_name);
            free(job.value_json);
        }
        /* else: spurious wake (shouldn't happen given the invariant above);
         * benign — loop and wait again. */
    }
}

/* ---- Public API ------------------------------------------------------ */

void rmaker_data_init(void)
{
    if (s_worker) {
        return;
    }
    s_lock          = xSemaphoreCreateMutex();
    s_pending_lock  = xSemaphoreCreateMutex();
    /* Counting semaphore — max value covers worst case of every set slot
     * full + one refresh + one homes-list fetch + the full multi-set
     * queue all queued on top. Worker takes once per work unit. */
    /* +4 covers one refresh, one homes fetch, one node-list fetch and
     * one group create/membership job on top of the set and multi queues. */
    s_pending_count = xSemaphoreCreateCounting(PENDING_SETS_CAPACITY + 4 + MULTI_QUEUE_CAP, 0);
    if (!s_lock || !s_pending_lock || !s_pending_count) {
        ESP_LOGE(TAG, "init: mutex / sem alloc failed");
        goto fail;
    }

    if (xTaskCreate(worker_task, "rmaker_data", 6144, NULL, 4, &s_worker) != pdPASS) {
        ESP_LOGE(TAG, "init: worker creation failed");
        goto fail;
    }
    /* Restore the persisted view label. The node cache itself is filled
     * once at boot by the UI prefetch, then by Reload and MQTT pushes. */
    scope_load_from_nvs();

    /* Wire up auto-init so the User-API client is ready before the boot
     * prefetch asks for nodes. Idempotent. */
    rmaker_user_api_auto_init_register();

    ESP_LOGI(TAG, "init done");
    return;

fail:
    if (s_pending_count) {
        vSemaphoreDelete(s_pending_count);
        s_pending_count = NULL;
    }
    if (s_pending_lock) {
        vSemaphoreDelete(s_pending_lock);
        s_pending_lock = NULL;
    }
    if (s_lock) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
    }
    s_worker = NULL;
}

void rmaker_data_set_params_transport(rmaker_data_set_params_fn fn)
{
    s_set_params_fn = fn;
}

void rmaker_data_request_refresh(void)
{
    if (!s_pending_lock) return;
    bool need_signal = false;
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    /* Don't add a lightweight job behind an already-pending full one —
     * the full fetch will produce a fresh, consistent snapshot anyway. */
    if (!s_refresh_pending && !s_full_refresh_pending) {
        s_refresh_pending = true;
        need_signal = true;
    }
    xSemaphoreGive(s_pending_lock);
    if (need_signal) {
        xSemaphoreGive(s_pending_count);
    }
}

void rmaker_data_request_full_refresh(void)
{
    if (!s_pending_lock) return;
    bool need_signal = false;
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    if (!s_full_refresh_pending) {
        s_full_refresh_pending = true;
        /* If a lightweight refresh was queued, it'll be absorbed by the
         * full pass when the worker drains. We've already counted that
         * unit on the semaphore, so reuse it instead of double-signaling. */
        need_signal = !s_refresh_pending;
    }
    xSemaphoreGive(s_pending_lock);
    if (need_signal) {
        xSemaphoreGive(s_pending_count);
    }
}

void rmaker_data_set_param(const char *node_id, const char *device_name,
                           const char *param_name, const char *value_json)
{
    if (!s_pending_lock || !node_id || !device_name || !param_name || !value_json) return;

    xSemaphoreTake(s_pending_lock, portMAX_DELAY);

    /* Coalesce: if there's already a pending entry for the same key,
     * overwrite its value_json. The worker will pick up the latest value
     * when it gets to that slot. No extra semaphore signal — slot is
     * already counted for. */
    for (size_t i = 0; i < s_pending_sets_count; i++) {
        pending_set_t *p = &s_pending_sets[i];
        if (strcmp(p->node_id,     node_id)     == 0 &&
            strcmp(p->device_name, device_name) == 0 &&
            strcmp(p->param_name,  param_name)  == 0) {
            char *new_val = strdup(value_json);
            if (new_val) {
                free(p->value_json);
                p->value_json = new_val;
            }
            xSemaphoreGive(s_pending_lock);
            return;
        }
    }

    pending_set_t entry = {
        .node_id = strdup(node_id),
        .device_name = strdup(device_name),
        .param_name = strdup(param_name),
        .value_json = strdup(value_json),
        .enqueue_tick = (uint32_t)xTaskGetTickCount(),
    };
    if (!entry.node_id || !entry.device_name || !entry.param_name || !entry.value_json) {
        free(entry.node_id);
        free(entry.device_name);
        free(entry.param_name);
        free(entry.value_json);
        xSemaphoreGive(s_pending_lock);
        ESP_LOGE(TAG, "pending set: strdup failed");
        return;
    }

    /* New key. If the array is full, evict the oldest by enqueue_tick —
     * pathological case (16 unique writable params being driven at once);
     * staying responsive matters more than preserving every distinct
     * write. Eviction is silent (debug log only). */
    pending_set_t *slot = NULL;
    bool fresh_slot = false;
    if (s_pending_sets_count < PENDING_SETS_CAPACITY) {
        slot = &s_pending_sets[s_pending_sets_count++];
        fresh_slot = true;
    } else {
        size_t oldest = 0;
        for (size_t i = 1; i < s_pending_sets_count; i++) {
            if ((uint32_t)(entry.enqueue_tick - s_pending_sets[i].enqueue_tick) >
                    (uint32_t)(entry.enqueue_tick - s_pending_sets[oldest].enqueue_tick)) {
                oldest = i;
            }
        }
        slot = &s_pending_sets[oldest];
        ESP_LOGW(TAG, "pending sets full; evicting %s.%s.%s",
                 slot->node_id, slot->device_name, slot->param_name);
        free(slot->node_id);
        free(slot->device_name);
        free(slot->param_name);
        free(slot->value_json);
    }

    *slot = entry;

    xSemaphoreGive(s_pending_lock);

    /* Only signal on a genuinely new pending unit. An eviction reused an
     * existing slot — net pending count unchanged. */
    if (fresh_slot) {
        xSemaphoreGive(s_pending_count);
    }
}

void rmaker_data_subscribe(rmaker_data_change_cb_t cb, void *user_data)
{
    s_change_cb       = cb;
    s_change_userdata = user_data;
}

void rmaker_data_set_marshaller(rmaker_data_marshal_fn fn)
{
    s_marshaller = fn;
}

void rmaker_data_register_pre_fetch(rmaker_data_pre_fetch_fn fn)
{
    s_pre_fetch = fn;
    s_pre_fetch_done = false;   /* re-run once after a re-registration */
}

rmaker_data_state_t  rmaker_data_state(void)            { return s_state; }
const rmaker_node_t *rmaker_data_nodes(size_t *count)
{
    if (count) *count = s_nodes_count;
    return s_nodes;
}

rmaker_data_scope_t  rmaker_data_get_scope(void)           { return s_scope; }
const char          *rmaker_data_get_scope_home_id(void)   { return s_scope_home_id; }
const char          *rmaker_data_get_scope_home_name(void) { return s_scope_home_name; }
const char          *rmaker_data_get_scope_room_id(void)   { return s_scope_room_id; }
const char          *rmaker_data_get_scope_room_name(void) { return s_scope_room_name; }
const rmaker_home_t *rmaker_data_home(void)                { return s_home; }

void rmaker_data_set_scope(rmaker_data_scope_t scope,
                           const char *home_id, const char *home_name,
                           const char *room_id, const char *room_name)
{
    if (!s_lock) return;
    /* Validate inputs against the scope. Setting an inconsistent state
     * is a programmer error — drop silently rather than corrupt NVS. */
    if (scope == RMAKER_DATA_SCOPE_HOME && !home_id) {
        ESP_LOGW(TAG, "set_scope HOME without home_id; ignored"); return;
    }
    if (scope == RMAKER_DATA_SCOPE_ROOM && (!home_id || !room_id)) {
        ESP_LOGW(TAG, "set_scope ROOM without home/room_id; ignored"); return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = (scope != s_scope) ||
                   ((home_id == NULL) != (s_scope_home_id == NULL)) ||
                   (home_id && s_scope_home_id && strcmp(home_id, s_scope_home_id) != 0) ||
                   ((room_id == NULL) != (s_scope_room_id == NULL)) ||
                   (room_id && s_scope_room_id && strcmp(room_id, s_scope_room_id) != 0);
    if (!changed) {
        xSemaphoreGive(s_lock);
        return;
    }

    s_scope = scope;
    free(s_scope_home_id);
    free(s_scope_home_name);
    free(s_scope_room_id);
    free(s_scope_room_name);
    s_scope_home_id   = home_id   ? strdup(home_id)   : NULL;
    s_scope_home_name = home_name ? strdup(home_name) : NULL;
    s_scope_room_id   = room_id   ? strdup(room_id)   : NULL;
    s_scope_room_name = room_name ? strdup(room_name) : NULL;

    scope_save_to_nvs();
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "scope changed: %d home=%s room=%s",
             (int)scope, home_id ? home_id : "-", room_id ? room_id : "-");
    notify();
}

esp_err_t rmaker_data_fetch_homes_list(rmaker_home_t **out, size_t *count)
{
    if (!ensure_api_inited()) return ESP_ERR_INVALID_STATE;
    return rmaker_home_fetch_all(out, count);
}

/* Apply a parsed param value into the typed cache entry. Returns true
 * iff the cached value changed. Caller holds s_lock. */
static bool apply_param_value_from_json(rmaker_param_t *par, const cJSON *pv)
{
    if (!par || !pv) return false;
    switch (par->dtype) {
    case RMAKER_PARAM_BOOL:
        if (cJSON_IsBool(pv)) {
            bool nv = cJSON_IsTrue(pv);
            if (par->value.b != nv) { par->value.b = nv; return true; }
        }
        break;
    case RMAKER_PARAM_INT:
        if (cJSON_IsNumber(pv)) {
            int32_t nv = (int32_t)pv->valuedouble;
            if (par->value.i != nv) { par->value.i = nv; return true; }
        }
        break;
    case RMAKER_PARAM_FLOAT:
        if (cJSON_IsNumber(pv)) {
            float nv = (float)pv->valuedouble;
            if (par->value.f != nv) { par->value.f = nv; return true; }
        }
        break;
    case RMAKER_PARAM_STRING:
        if (cJSON_IsString(pv) && pv->valuestring) {
            if (!par->value.s || strcmp(par->value.s, pv->valuestring) != 0) {
                char *dup = strdup(pv->valuestring);
                if (!dup) return false;
                free(par->value.s);
                par->value.s = dup;
                return true;
            }
        }
        break;
    default:
        break;
    }
    return false;
}

void rmaker_data_set_schedules_fn(rmaker_data_schedules_fn_t fn)
{
    s_schedules_fn = fn;
}

/* Device reports {"Schedule":{"Schedules":[{...}]}}. The array is a
 * service param, not a device param, and its JSON type is array (or a
 * string that contains the array). Return a heap copy of the array text. */
static char *schedules_json_from_payload(const cJSON *root)
{
    const cJSON *svc = cJSON_GetObjectItemCaseSensitive(root, "Schedule");
    const cJSON *arr = NULL;
    if (cJSON_IsObject(svc)) {
        arr = cJSON_GetObjectItemCaseSensitive(svc, "Schedules");
        if (!arr) arr = cJSON_GetObjectItemCaseSensitive(svc, "Schedule");
    } else if (cJSON_IsArray(svc)) {
        arr = svc;
    }
    if (!arr) {
        const cJSON *alt = cJSON_GetObjectItemCaseSensitive(root, "Schedules");
        if (cJSON_IsArray(alt) || cJSON_IsString(alt)) arr = alt;
        else if (cJSON_IsObject(alt)) {
            arr = cJSON_GetObjectItemCaseSensitive(alt, "Schedules");
        }
    }
    if (cJSON_IsArray(arr)) return cJSON_PrintUnformatted(arr);
    if (cJSON_IsString(arr) && arr->valuestring && arr->valuestring[0] == '[') {
        return strdup(arr->valuestring);
    }
    return NULL;
}

void rmaker_data_apply_mqtt_update(const char *node_id,
                                   const char *payload,
                                   size_t payload_len)
{
    if (!s_lock || !node_id || !payload || payload_len == 0) return;

    cJSON *root = cJSON_ParseWithLength(payload, payload_len);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }

    char *sched_json = schedules_json_from_payload(root);

    bool any_change = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* Locate the node in the cache. If the node isn't present (e.g.
     * outside the active scope, or a full fetch hasn't happened yet),
     * silently drop the update — same convention as the REST
     * lightweight-refresh merger. */
    rmaker_node_t *node = NULL;
    for (size_t i = 0; i < s_nodes_count; i++) {
        if (s_nodes[i].id && strcmp(s_nodes[i].id, node_id) == 0) {
            node = &s_nodes[i];
            break;
        }
    }
    if (!node) {
        xSemaphoreGive(s_lock);
        cJSON_Delete(root);
        if (sched_json) {
            ESP_LOGI(TAG, "mqtt schedules %s (%u bytes), node not in cache",
                     node_id, (unsigned)strlen(sched_json));
            if (s_schedules_fn) s_schedules_fn(node_id, sched_json);
            free(sched_json);
        }
        return;
    }

    /* Walk top-level keys = device names (Connectivity is special). */
    for (cJSON *kv = root->child; kv; kv = kv->next) {
        const char *key = kv->string;
        if (!key) continue;

        /* esp.service.connectivity uses a service named "Connectivity"
         * with a "Connected" bool param. We surface it as the node's
         * online flag so existing UI dimming logic just works. */
        if (strcmp(key, "Connectivity") == 0 && cJSON_IsObject(kv)) {
            const cJSON *c = cJSON_GetObjectItemCaseSensitive(kv, "Connected");
            if (cJSON_IsBool(c)) {
                bool nv = cJSON_IsTrue(c);
                if (node->online != nv) {
                    node->online = nv;
                    any_change = true;
                    ESP_LOGI(TAG, "mqtt apply: %s online -> %s",
                             node_id, nv ? "true" : "false");
                }
            }
            continue;
        }

        if (!cJSON_IsObject(kv) && !cJSON_IsArray(kv)) continue;
        /* Schedule is a service. Its array is handled below, not as a
         * device param (those only accept bool / int / float / string). */
        if (strcmp(key, "Schedule") == 0 || strcmp(key, "Schedules") == 0) continue;
        /* POP / Type live on the node so local control does not re-fetch
         * params for every device. */
        if (strcmp(key, "Local Control") == 0 && cJSON_IsObject(kv)) {
            rmaker_node_set_local_ctrl(node, kv);
            any_change = true;
            continue;
        }

        /* Match device by static config name. */
        rmaker_device_t *dev = NULL;
        for (size_t d = 0; d < node->devices_count; d++) {
            if (node->devices[d].name && strcmp(node->devices[d].name, key) == 0) {
                dev = &node->devices[d];
                break;
            }
        }
        if (!dev) continue;

        bool dev_name_changed = false;
        for (cJSON *pv = kv->child; pv; pv = pv->next) {
            const char *pname = pv->string;
            if (!pname) continue;
            rmaker_param_t *par = NULL;
            for (size_t p = 0; p < dev->params_count; p++) {
                if (dev->params[p].name &&
                    strcmp(dev->params[p].name, pname) == 0) {
                    par = &dev->params[p];
                    break;
                }
            }
            if (!par) continue;
            if (apply_param_value_from_json(par, pv)) {
                any_change = true;
                /* Per-param trace — useful for confirming a phone-app
                 * slider drag is landing on the controller. The value
                 * stringification mirrors what render_readonly_row does
                 * so the log reads naturally regardless of dtype. */
                switch (par->dtype) {
                case RMAKER_PARAM_BOOL:
                    ESP_LOGI(TAG, "mqtt apply: %s.%s.%s = %s",
                             node_id, key, pname, par->value.b ? "true" : "false");
                    break;
                case RMAKER_PARAM_INT:
                    ESP_LOGI(TAG, "mqtt apply: %s.%s.%s = %ld",
                             node_id, key, pname, (long)par->value.i);
                    break;
                case RMAKER_PARAM_FLOAT:
                    ESP_LOGI(TAG, "mqtt apply: %s.%s.%s = %g",
                             node_id, key, pname, (double)par->value.f);
                    break;
                case RMAKER_PARAM_STRING:
                    ESP_LOGI(TAG, "mqtt apply: %s.%s.%s = \"%s\"",
                             node_id, key, pname,
                             par->value.s ? par->value.s : "");
                    break;
                default:
                    ESP_LOGI(TAG, "mqtt apply: %s.%s.%s changed (dtype=%d)",
                             node_id, key, pname, (int)par->dtype);
                    break;
                }
                if (par->type && strcmp(par->type, "esp.param.name") == 0) {
                    dev_name_changed = true;
                }
            }
        }

        if (dev_name_changed) {
            /* Refresh the device's display_name from the just-updated
             * esp.param.name value so tiles repaint with the rename. */
            rmaker_device_refresh_display_name(dev);
        }
    }

    xSemaphoreGive(s_lock);
    cJSON_Delete(root);

    if (sched_json) {
        ESP_LOGI(TAG, "mqtt schedules %s (%u bytes)",
                 node_id, (unsigned)strlen(sched_json));
        if (s_schedules_fn) s_schedules_fn(node_id, sched_json);
        free(sched_json);
    }

    if (any_change) {
        notify();
    }
}

void rmaker_data_request_multi_set(const char *payload_json)
{
    if (!s_pending_lock || !payload_json) return;
    char *dup = strdup(payload_json);
    if (!dup) return;

    bool added = false;
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    if (s_pending_multi_count < MULTI_QUEUE_CAP) {
        s_pending_multi[s_pending_multi_count++] = dup;
        added = true;
    } else {
        /* Queue full — drop the oldest slot to make room for this one
         * (preserves the user's most recent intent). Pathological case;
         * a scene larger than MULTI_QUEUE_CAP * MAX_PER_REQUEST nodes,
         * or multiple back-to-back fan-outs while the worker is still
         * draining. */
        ESP_LOGW(TAG, "multi-set queue full (%u); evicting oldest",
                 (unsigned)MULTI_QUEUE_CAP);
        free(s_pending_multi[0]);
        for (size_t i = 0; i + 1 < MULTI_QUEUE_CAP; i++) {
            s_pending_multi[i] = s_pending_multi[i + 1];
        }
        s_pending_multi[MULTI_QUEUE_CAP - 1] = dup;
        /* Net work-unit count unchanged — we evicted and added in
         * lock-step, so don't bump the semaphore. */
    }
    xSemaphoreGive(s_pending_lock);
    if (added) {
        xSemaphoreGive(s_pending_count);
    }
}

void rmaker_data_request_homes_list_fetch(rmaker_data_homes_cb_t cb, void *user)
{
    if (!s_pending_lock) {
        if (cb) cb(NULL, 0, ESP_ERR_INVALID_STATE, user);
        return;
    }
    bool need_signal = false;
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    /* Only one homes-list job pending at a time; subsequent requests
     * just overwrite the cb with the latest one (the older requester
     * is silently dropped — fits the "settings is open, last interaction
     * wins" UX). */
    s_homes_cb      = cb;
    s_homes_cb_user = user;
    if (!s_homes_pending) {
        s_homes_pending = true;
        need_signal     = true;
    }
    xSemaphoreGive(s_pending_lock);
    if (need_signal) {
        xSemaphoreGive(s_pending_count);
    }
}

void rmaker_data_request_nodes_fetch(rmaker_data_nodes_cb_t cb, void *user)
{
    if (!s_pending_lock) {
        if (cb) cb(NULL, 0, ESP_ERR_INVALID_STATE, user);
        return;
    }
    bool need_signal = false;
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    s_nodes_cb      = cb;
    s_nodes_cb_user = user;
    if (!s_nodes_pending) {
        s_nodes_pending = true;
        need_signal     = true;
    }
    xSemaphoreGive(s_pending_lock);
    if (need_signal) {
        xSemaphoreGive(s_pending_count);
    }
}

void rmaker_data_request_group_job(rmaker_group_job_kind_t kind,
                                   const char *group_id,
                                   const char *payload,
                                   rmaker_data_group_cb_t cb,
                                   void *user)
{
    bool need_id = kind == RMAKER_GROUP_JOB_OPERATE || kind == RMAKER_GROUP_JOB_DELETE;
    bool need_payload = kind != RMAKER_GROUP_JOB_DELETE;
    if (!s_pending_lock || (need_payload && !payload) ||
        (need_id && (!group_id || !group_id[0]))) {
        if (cb) cb(ESP_ERR_INVALID_ARG, NULL, user);
        return;
    }
    char *id_copy = (group_id && group_id[0]) ? strdup(group_id) : NULL;
    char *payload_copy = (payload && payload[0]) ? strdup(payload) : NULL;
    if ((need_payload && !payload_copy) || (need_id && !id_copy)) {
        free(id_copy);
        free(payload_copy);
        if (cb) cb(ESP_ERR_NO_MEM, NULL, user);
        return;
    }

    bool busy = false;
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    if (s_group_pending) {
        busy = true;
    } else {
        s_group_pending = true;
        s_group_kind    = kind;
        s_group_id      = id_copy;
        s_group_payload = payload_copy;
        s_group_cb      = cb;
        s_group_user    = user;
        id_copy         = NULL;
        payload_copy    = NULL;
    }
    xSemaphoreGive(s_pending_lock);

    if (busy) {
        free(id_copy);
        free(payload_copy);
        if (cb) cb(ESP_ERR_INVALID_STATE, NULL, user);
        return;
    }
    xSemaphoreGive(s_pending_count);
}

void rmaker_data_lock(void)   { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
void rmaker_data_unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Typed RainMaker node model parsers. JSON walkers that turn the raw
 * /v1/user/nodes responses into rmaker_node_t / rmaker_device_t /
 * rmaker_param_t / rmaker_scene_t trees plus a paginating fetch helper. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "rmaker_node_model.h"
#include "app_rmaker_user_api.h"

static const char *TAG = "rmaker_node_model";

/* Forward declarations for helpers defined further down. The display-
 * name updater is wrapped by the public rmaker_device_refresh_display_name
 * for use by MQTT-update consumers. */
static void update_device_display_name(rmaker_device_t *dev);

static void local_ctrl_reset(rmaker_node_t *n)
{
    free(n->local_ctrl_pop);
    n->local_ctrl_pop = NULL;
    n->has_local_ctrl = false;
    n->local_ctrl_type = -1;
}

void rmaker_node_set_local_ctrl(rmaker_node_t *node, const cJSON *service)
{
    if (!node) {
        return;
    }
    local_ctrl_reset(node);
    node->local_ctrl_known = true;
    if (!cJSON_IsObject(service)) {
        return;
    }
    node->has_local_ctrl = true;
    const cJSON *pop = cJSON_GetObjectItemCaseSensitive(service, "POP");
    if (cJSON_IsString(pop) && pop->valuestring && pop->valuestring[0]) {
        node->local_ctrl_pop = strdup(pop->valuestring);
    }
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(service, "Type");
    if (cJSON_IsNumber(type)) {
        node->local_ctrl_type = type->valueint;
    }
}

/* params is the node-list "params" object. A missing Local Control key
 * means this node has no LAN service; do not leave the old POP in place. */
static void local_ctrl_from_params(rmaker_node_t *n, const cJSON *params)
{
    if (!cJSON_IsObject(params)) {
        local_ctrl_reset(n);
        n->local_ctrl_known = false;
        return;
    }
    const cJSON *lc = cJSON_GetObjectItemCaseSensitive(params, "Local Control");
    rmaker_node_set_local_ctrl(n, cJSON_IsObject(lc) ? lc : NULL);
}

void rmaker_device_refresh_display_name(rmaker_device_t *dev)
{
    if (dev) update_device_display_name(dev);
}
static void load_scenes_from_blob(rmaker_node_t *out, const cJSON *params_blob);

/* ---- Free helpers ----------------------------------------------------- */

static void free_param(rmaker_param_t *p)
{
    free(p->name);
    free(p->type);
    if (p->dtype == RMAKER_PARAM_STRING) {
        free(p->value.s);
    }
}

static void free_device(rmaker_device_t *d)
{
    free(d->name);
    free(d->display_name);
    free(d->type);
    free(d->primary_param);
    for (size_t i = 0; i < d->params_count; i++) {
        free_param(&d->params[i]);
    }
    free(d->params);
}

static void free_scene(rmaker_scene_t *s)
{
    free(s->id);
    free(s->name);
    for (size_t i = 0; i < s->target_devices_count; i++) {
        free(s->target_devices[i]);
    }
    free(s->target_devices);
}

void rmaker_node_free(rmaker_node_t *n)
{
    if (!n) return;
    free(n->id);
    free(n->name);
    free(n->type);
    free(n->fw_version);
    free(n->scene_service);
    free(n->scene_param);
    free(n->local_ctrl_pop);
    for (size_t i = 0; i < n->devices_count; i++) {
        free_device(&n->devices[i]);
    }
    free(n->devices);
    for (size_t i = 0; i < n->scenes_count; i++) {
        free_scene(&n->scenes[i]);
    }
    free(n->scenes);
    memset(n, 0, sizeof(*n));
}

void rmaker_node_array_free(rmaker_node_t *nodes, size_t count)
{
    if (!nodes) return;
    for (size_t i = 0; i < count; i++) {
        rmaker_node_free(&nodes[i]);
    }
    free(nodes);
}

/* ---- Parsing helpers -------------------------------------------------- */

static char *jdup(const cJSON *s)
{
    return (s && cJSON_IsString(s)) ? strdup(s->valuestring) : NULL;
}

static rmaker_param_dtype_t parse_dtype(const char *s)
{
    if (!s) return RMAKER_PARAM_OTHER;
    if (!strcmp(s, "bool"))   return RMAKER_PARAM_BOOL;
    if (!strcmp(s, "int"))    return RMAKER_PARAM_INT;
    if (!strcmp(s, "float"))  return RMAKER_PARAM_FLOAT;
    if (!strcmp(s, "string")) return RMAKER_PARAM_STRING;
    return RMAKER_PARAM_OTHER;
}

static rmaker_param_ui_t parse_ui(const char *s)
{
    if (!s) return RMAKER_UI_NONE;
    if (!strcmp(s, "esp.ui.toggle"))      return RMAKER_UI_TOGGLE;
    if (!strcmp(s, "esp.ui.slider"))      return RMAKER_UI_SLIDER;
    if (!strcmp(s, "esp.ui.hue-slider"))  return RMAKER_UI_HUE_SLIDER;
    if (!strcmp(s, "esp.ui.dropdown"))    return RMAKER_UI_DROPDOWN;
    if (!strcmp(s, "esp.ui.text"))        return RMAKER_UI_TEXT;
    if (!strcmp(s, "esp.ui.trigger"))     return RMAKER_UI_TRIGGER;
    return RMAKER_UI_NONE;
}

/* Pull current value for a given device.param from the runtime params blob. */
static void apply_param_value(rmaker_param_t *out,
                              const cJSON *params_blob,
                              const char *device_name)
{
    if (!params_blob || !device_name) return;
    const cJSON *device = cJSON_GetObjectItemCaseSensitive(params_blob, device_name);
    if (!cJSON_IsObject(device)) return;
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(device, out->name);
    if (!v) return;

    switch (out->dtype) {
    case RMAKER_PARAM_BOOL:
        if (cJSON_IsBool(v)) out->value.b = cJSON_IsTrue(v);
        break;
    case RMAKER_PARAM_INT:
        if (cJSON_IsNumber(v)) out->value.i = (int32_t)v->valuedouble;
        break;
    case RMAKER_PARAM_FLOAT:
        if (cJSON_IsNumber(v)) out->value.f = (float)v->valuedouble;
        break;
    case RMAKER_PARAM_STRING:
        if (cJSON_IsString(v) && v->valuestring) {
            free(out->value.s);
            out->value.s = strdup(v->valuestring);
        }
        break;
    default:
        break;
    }
}

static bool parse_device(rmaker_device_t *out,
                         const cJSON *device_cfg,
                         const cJSON *params_blob)
{
    memset(out, 0, sizeof(*out));
    out->name          = jdup(cJSON_GetObjectItemCaseSensitive(device_cfg, "name"));
    if (!out->name) {
        return false;
    }
    out->type          = jdup(cJSON_GetObjectItemCaseSensitive(device_cfg, "type"));
    out->primary_param = jdup(cJSON_GetObjectItemCaseSensitive(device_cfg, "primary"));

    const cJSON *params_arr = cJSON_GetObjectItemCaseSensitive(device_cfg, "params");
    int n = cJSON_GetArraySize(params_arr);
    if (n <= 0) return out->name != NULL;

    out->params = calloc((size_t)n, sizeof(rmaker_param_t));
    if (!out->params) {
        free_device(out);
        return false;
    }

    for (int i = 0; i < n; i++) {
        const cJSON   *pj = cJSON_GetArrayItem(params_arr, i);
        rmaker_param_t *p = &out->params[out->params_count];

        p->name  = jdup(cJSON_GetObjectItemCaseSensitive(pj, "name"));
        p->type  = jdup(cJSON_GetObjectItemCaseSensitive(pj, "type"));
        p->dtype = parse_dtype(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pj, "data_type")));
        p->ui    = parse_ui(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pj, "ui_type")));

        const cJSON *props = cJSON_GetObjectItemCaseSensitive(pj, "properties");
        if (cJSON_IsArray(props)) {
            int pn = cJSON_GetArraySize(props);
            for (int j = 0; j < pn; j++) {
                const cJSON *pp = cJSON_GetArrayItem(props, j);
                if (cJSON_IsString(pp) && pp->valuestring &&
                    !strcmp(pp->valuestring, "write")) {
                    p->writable = true;
                    break;
                }
            }
        }

        const cJSON *bounds = cJSON_GetObjectItemCaseSensitive(pj, "bounds");
        if (cJSON_IsObject(bounds)) {
            const cJSON *mn = cJSON_GetObjectItemCaseSensitive(bounds, "min");
            const cJSON *mx = cJSON_GetObjectItemCaseSensitive(bounds, "max");
            const cJSON *st = cJSON_GetObjectItemCaseSensitive(bounds, "step");
            if (cJSON_IsNumber(mn)) p->i_min  = (int32_t)mn->valuedouble;
            if (cJSON_IsNumber(mx)) p->i_max  = (int32_t)mx->valuedouble;
            if (cJSON_IsNumber(st)) p->i_step = (int32_t)st->valuedouble;
        }

        apply_param_value(p, params_blob, out->name);
        out->params_count++;
    }

    update_device_display_name(out);
    return true;
}

/* Free just the scenes array on a node — used by the lightweight refresh
 * path before re-loading scenes from a fresh params blob. */
static void free_node_scenes(rmaker_node_t *n)
{
    for (size_t i = 0; i < n->scenes_count; i++) {
        free_scene(&n->scenes[i]);
    }
    free(n->scenes);
    n->scenes = NULL;
    n->scenes_count = 0;
}

/* Re-resolve a device's display_name from the runtime esp.param.name
 * value (what the phone app writes when the user renames a device).
 * Falls back to the static config name. */
static void update_device_display_name(rmaker_device_t *dev)
{
    char *new_display = NULL;
    for (size_t i = 0; i < dev->params_count; i++) {
        const rmaker_param_t *par = &dev->params[i];
        if (par->type && strcmp(par->type, "esp.param.name") == 0 &&
            par->dtype == RMAKER_PARAM_STRING &&
            par->value.s && par->value.s[0]) {
            new_display = strdup(par->value.s);
            break;
        }
    }
    if (!new_display && dev->name) new_display = strdup(dev->name);
    if (new_display) {
        free(dev->display_name);
        dev->display_name = new_display;
    }
}

/* Load scenes from a params blob given that out->scene_service /
 * scene_param are already resolved. Replaces any existing scenes list. */
static void load_scenes_from_blob(rmaker_node_t *out, const cJSON *params_blob)
{
    if (!out->scene_service || !out->scene_param) return;
    free_node_scenes(out);

    const cJSON *svc_blob = cJSON_GetObjectItemCaseSensitive(params_blob, out->scene_service);
    if (!cJSON_IsObject(svc_blob)) return;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(svc_blob, out->scene_param);
    if (!cJSON_IsArray(arr)) return;

    int n = cJSON_GetArraySize(arr);
    if (n <= 0) return;
    out->scenes = calloc((size_t)n, sizeof(rmaker_scene_t));
    if (!out->scenes) return;

    for (int i = 0; i < n; i++) {
        const cJSON   *sc = cJSON_GetArrayItem(arr, i);
        rmaker_scene_t *s = &out->scenes[out->scenes_count];
        s->id   = jdup(cJSON_GetObjectItemCaseSensitive(sc, "id"));
        s->name = jdup(cJSON_GetObjectItemCaseSensitive(sc, "name"));
        if (!s->id && !s->name) continue;
        /* If JSON only has "name" treat it as the id too. */
        if (!s->id && s->name)   s->id   = strdup(s->name);
        if (!s->name && s->id)   s->name = strdup(s->id);

        /* Walk the action object's top-level keys (device names) and
         * stash a strdup'd copy. We never serialise the action JSON
         * itself — scenes are non-editable on the controller, and the
         * device-name list is enough for "what does this scene touch?". */
        const cJSON *action = cJSON_GetObjectItemCaseSensitive(sc, "action");
        if (cJSON_IsObject(action)) {
            int kn = 0;
            for (cJSON *child = action->child; child; child = child->next) kn++;
            if (kn > 0) {
                s->target_devices = calloc((size_t)kn, sizeof(char *));
                if (s->target_devices) {
                    for (cJSON *child = action->child; child; child = child->next) {
                        if (child->string) {
                            s->target_devices[s->target_devices_count++] = strdup(child->string);
                        }
                    }
                }
            }
        }
        out->scenes_count++;
    }
}

/* Walk services to find the scenes service, then load the scene array
 * from params[<service>][<param>]. Used during the full-fetch parse. */
static void parse_scenes(rmaker_node_t *out,
                         const cJSON *services_arr,
                         const cJSON *params_blob)
{
    if (!cJSON_IsArray(services_arr)) return;

    int sn = cJSON_GetArraySize(services_arr);
    for (int i = 0; i < sn; i++) {
        const cJSON *svc      = cJSON_GetArrayItem(services_arr, i);
        const cJSON *type_obj = cJSON_GetObjectItemCaseSensitive(svc, "type");
        if (!cJSON_IsString(type_obj) || !type_obj->valuestring) continue;
        if (strcmp(type_obj->valuestring, "esp.service.scenes") != 0) continue;

        out->scene_service = jdup(cJSON_GetObjectItemCaseSensitive(svc, "name"));
        const cJSON *params_arr = cJSON_GetObjectItemCaseSensitive(svc, "params");
        if (cJSON_IsArray(params_arr) && cJSON_GetArraySize(params_arr) > 0) {
            const cJSON *p0 = cJSON_GetArrayItem(params_arr, 0);
            out->scene_param = jdup(cJSON_GetObjectItemCaseSensitive(p0, "name"));
        }
        break;
    }

    load_scenes_from_blob(out, params_blob);
}

/* ---- Public parse API ------------------------------------------------- */

bool rmaker_node_parse(rmaker_node_t *out, const cJSON *nd)
{
    if (!out || !nd) return false;
    memset(out, 0, sizeof(*out));
    out->id = jdup(cJSON_GetObjectItemCaseSensitive(nd, "id"));
    if (!out->id) return false;

    const cJSON *primary = cJSON_GetObjectItemCaseSensitive(nd, "primary");
    out->primary_role    = cJSON_IsTrue(primary);

    const cJSON *status  = cJSON_GetObjectItemCaseSensitive(nd, "status");
    const cJSON *conn    = cJSON_GetObjectItemCaseSensitive(status, "connectivity");
    const cJSON *connect = cJSON_GetObjectItemCaseSensitive(conn, "connected");
    out->online          = cJSON_IsTrue(connect);

    const cJSON *config  = cJSON_GetObjectItemCaseSensitive(nd, "config");
    const cJSON *info    = cJSON_GetObjectItemCaseSensitive(config, "info");
    out->name            = jdup(cJSON_GetObjectItemCaseSensitive(info, "name"));
    out->type            = jdup(cJSON_GetObjectItemCaseSensitive(info, "type"));
    out->fw_version      = jdup(cJSON_GetObjectItemCaseSensitive(info, "fw_version"));

    const cJSON *params_blob = cJSON_GetObjectItemCaseSensitive(nd, "params");
    const cJSON *devs_arr    = cJSON_GetObjectItemCaseSensitive(config, "devices");
    int dn = cJSON_GetArraySize(devs_arr);
    if (dn > 0) {
        out->devices = calloc((size_t)dn, sizeof(rmaker_device_t));
        if (out->devices) {
            for (int i = 0; i < dn; i++) {
                const cJSON *dj = cJSON_GetArrayItem(devs_arr, i);
                if (parse_device(&out->devices[out->devices_count], dj, params_blob)) {
                    out->devices_count++;
                }
            }
        }
    }

    parse_scenes(out, cJSON_GetObjectItemCaseSensitive(config, "services"), params_blob);
    local_ctrl_from_params(out, params_blob);
    return true;
}

bool rmaker_node_array_parse(const cJSON *details_array,
                             rmaker_node_t **out_nodes, size_t *out_count)
{
    if (!out_nodes || !out_count) return false;
    *out_nodes = NULL;
    *out_count = 0;

    int n = cJSON_GetArraySize(details_array);
    if (n <= 0) return true;

    rmaker_node_t *nodes = calloc((size_t)n, sizeof(rmaker_node_t));
    if (!nodes) return false;

    size_t count = 0;
    for (int i = 0; i < n; i++) {
        const cJSON *nd = cJSON_GetArrayItem(details_array, i);
        if (rmaker_node_parse(&nodes[count], nd)) {
            count++;
        }
    }
    *out_nodes = nodes;
    *out_count = count;
    return true;
}

/* ---- Pagination + parse one-shot -------------------------------------- */

/* Walk paginated /v1/user/nodes responses, accumulating the
 * `node_details` array entries into a single cJSON array. The query
 * string distinguishes the full-detail fetch (config + params + status)
 * from the lightweight refresh (params + status only). */
static cJSON *fetch_pages(const char *base_query, const char *what)
{
    cJSON *all = cJSON_CreateArray();
    if (!all) return NULL;

    char *next_id = NULL;
    int   pages   = 0;

    do {
        char *query = NULL;
        if (next_id) {
            asprintf(&query, "%s&start_id=%s", base_query, next_id);
        } else {
            query = strdup(base_query);
        }
        if (!query) goto fail;

        app_rmaker_user_api_request_config_t cfg = {
            .reuse_session    = true,
            .api_type         = APP_RMAKER_USER_API_TYPE_GET,
            .api_name         = "user/nodes",
            .api_version      = "v1",
            .api_query_params = query,
            .api_payload      = NULL,
        };

        /* Per-page retry. The user_api layer already retries once on a
         * stale persistent connection; this outer loop catches the
         * harder cases (genuine network blip, backend 5xx,
         * read-timeout-after-reconnect) so a single bad page doesn't
         * abort the whole multi-page fetch. Two attempts with a 500 ms
         * gap between them — flaky cellular bridges typically recover
         * inside that window. */
        char *resp   = NULL;
        int   status = 0;
        esp_err_t err = ESP_FAIL;
        for (int attempt = 0; attempt < 2; attempt++) {
            free(resp); resp = NULL;
            status = 0;
            err = app_rmaker_user_api_generic(&cfg, &status, &resp);
            if (err == ESP_OK && status == 200 && resp) break;
            ESP_LOGW(TAG, "%s page %d attempt %d failed: 0x%x status=%d",
                     what, pages, attempt, (unsigned)err, status);
            if (attempt + 1 < 2) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
        }
        free(query);
        free(next_id);
        next_id = NULL;

        if (err != ESP_OK || status != 200 || !resp) {
            ESP_LOGE(TAG, "%s page %d failed after retries: 0x%x status=%d",
                     what, pages, (unsigned)err, status);
            free(resp);
            goto fail;
        }

        cJSON *root = cJSON_Parse(resp);
        free(resp);
        if (!root) {
            ESP_LOGE(TAG, "%s cJSON_Parse failed page %d", what, pages);
            goto fail;
        }

        cJSON *details = cJSON_GetObjectItem(root, "node_details");
        if (cJSON_IsArray(details)) {
            cJSON *item;
            while ((item = cJSON_DetachItemFromArray(details, 0)) != NULL) {
                cJSON_AddItemToArray(all, item);
            }
        }

        cJSON *nid = cJSON_GetObjectItem(root, "next_id");
        if (cJSON_IsString(nid) && nid->valuestring && nid->valuestring[0]) {
            next_id = strdup(nid->valuestring);
        }
        cJSON_Delete(root);

        pages++;
        if (pages > 20) {
            ESP_LOGW(TAG, "stopping at page %d (safety cap)", pages);
            break;
        }
    } while (next_id);

    free(next_id);
    ESP_LOGD(TAG, "%s: %d page(s), %d entries",
             what, pages, cJSON_GetArraySize(all));
    return all;

fail:
    free(next_id);
    cJSON_Delete(all);
    return NULL;
}

static cJSON *fetch_all_pages(void)
{
    return fetch_pages(
        "node_details=true&status=true&config=true&params=true&show_tags=true&is_matter=false",
        "fetch_all");
}

static cJSON *fetch_status_params_pages(void)
{
    return fetch_pages("params=true&status=true&is_matter=false",
                       "status_params");
}

esp_err_t rmaker_node_fetch_all(rmaker_node_t **out, size_t *count)
{
    if (!out || !count) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    *count = 0;

    cJSON *all = fetch_all_pages();
    if (!all) return ESP_FAIL;

    bool ok = rmaker_node_array_parse(all, out, count);
    cJSON_Delete(all);
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
}

/* Find the cached node by id. Linear scan — node counts here are small
 * (single-digit to low hundreds) and the lightweight merge runs at most
 * once per refresh, so a hash table isn't worth the heap. */
static rmaker_node_t *find_node_by_id(rmaker_node_t *nodes, size_t count,
                                      const char *id)
{
    if (!id) return NULL;
    for (size_t i = 0; i < count; i++) {
        if (nodes[i].id && strcmp(nodes[i].id, id) == 0) return &nodes[i];
    }
    return NULL;
}

esp_err_t rmaker_node_apply_status_params(rmaker_node_t *nodes, size_t count)
{
    if (!nodes || count == 0) return ESP_ERR_INVALID_ARG;

    cJSON *all = fetch_status_params_pages();
    if (!all) return ESP_FAIL;

    int n = cJSON_GetArraySize(all);
    int merged = 0;
    for (int i = 0; i < n; i++) {
        const cJSON *e  = cJSON_GetArrayItem(all, i);
        const char  *id = cJSON_GetStringValue(cJSON_GetObjectItem(e, "id"));
        rmaker_node_t *node = find_node_by_id(nodes, count, id);
        if (!node) continue;

        const cJSON *status  = cJSON_GetObjectItem(e, "status");
        const cJSON *conn    = cJSON_GetObjectItem(status, "connectivity");
        const cJSON *connect = cJSON_GetObjectItem(conn, "connected");
        if (cJSON_IsBool(connect)) node->online = cJSON_IsTrue(connect);

        const cJSON *params_blob = cJSON_GetObjectItem(e, "params");
        for (size_t d = 0; d < node->devices_count; d++) {
            rmaker_device_t *dev = &node->devices[d];
            for (size_t p = 0; p < dev->params_count; p++) {
                apply_param_value(&dev->params[p], params_blob, dev->name);
            }
            update_device_display_name(dev);
        }

        /* Reload scenes — they live under the scenes service in the
         * params blob, so they're available on the lightweight path too.
         * Requires that a prior full fetch resolved scene_service /
         * scene_param. */
        if (cJSON_IsObject(params_blob)) {
            local_ctrl_from_params(node, params_blob);
        }
        if (node->scene_service && node->scene_param) {
            load_scenes_from_blob(node, params_blob);
        }
        merged++;
    }
    cJSON_Delete(all);

    ESP_LOGD(TAG, "apply_status_params: merged %d / %d entries into %u-node cache",
             merged, n, (unsigned)count);
    return ESP_OK;
}

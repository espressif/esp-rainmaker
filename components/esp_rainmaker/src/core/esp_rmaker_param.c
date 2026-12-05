// Copyright 2020 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include <sdkconfig.h>
#include <time.h>
#include <string.h>
#include <stdint.h>
#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>

#include <json_parser.h>
#include <json_generator.h>

#include <esp_rmaker_core.h>
#include <esp_rmaker_standard_types.h>
#include <esp_rmaker_mqtt.h>
#include <esp_rmaker_utils.h>
#include <esp_rmaker_connectivity.h>
#include "esp_rmaker_mqtt_topics.h"
#include "esp_rmaker_internal.h"

#define TS_DATA_VERSION                         "2021-09-13"

#define ESP_RMAKER_ALERT_KEY                    "esp.alert.str"

#define RMAKER_ALERT_STR_MARGIN         25 /* To accommodate rest of the alert payload {"esp.alert.str":""}  */
#define MAX_TS_DATA_PARAM_NAME          66 /* Time series data param name is of the format <device_name>.<param_name> */

#define RMAKER_GROUP_NVS_NAMESPACE  "rmaker_group"
#define GROUP_ID_KEY                "group_id"

static size_t max_node_params_size = CONFIG_ESP_RMAKER_MAX_PARAM_DATA_SIZE;
/* This buffer will be allocated once and will be reused for all param updates.
 * It may be reallocated if the params size becomes too large */

static char publish_topic[MQTT_TOPIC_BUFFER_SIZE];
static bool esp_rmaker_params_mqtt_init_done;

static const char *TAG = "esp_rmaker_param";

/* Add this to track active group_id */
static char *active_group_id = NULL;

static const char *cb_srcs[ESP_RMAKER_REQ_SRC_MAX] = {
    [ESP_RMAKER_REQ_SRC_INIT] = "Init",
    [ESP_RMAKER_REQ_SRC_CLOUD] = "Cloud",
    [ESP_RMAKER_REQ_SRC_SCHEDULE] = "Schedule",
    [ESP_RMAKER_REQ_SRC_SCENE_ACTIVATE] = "Scene Activate",
    [ESP_RMAKER_REQ_SRC_SCENE_DEACTIVATE] = "Scene Deactivate",
    [ESP_RMAKER_REQ_SRC_LOCAL] = "Local",
    [ESP_RMAKER_REQ_SRC_CMD_RESP] = "Command Response",
    [ESP_RMAKER_REQ_SRC_FIRMWARE] = "Firmware",
    [ESP_RMAKER_REQ_SRC_BLE_LOCAL] = "BLE",
};

const char *esp_rmaker_device_cb_src_to_str(esp_rmaker_req_src_t src)
{
    if ((src >= 0) && (src < ESP_RMAKER_REQ_SRC_MAX)) {
        return cb_srcs[src];
    }
    return NULL;
}

esp_rmaker_param_val_t esp_rmaker_bool(bool val)
{
    esp_rmaker_param_val_t param_val = {
        .type = RMAKER_VAL_TYPE_BOOLEAN,
        .val.b = val
    };
    return param_val;
}

esp_rmaker_param_val_t esp_rmaker_int(int val)
{
    esp_rmaker_param_val_t param_val = {
        .type = RMAKER_VAL_TYPE_INTEGER,
        .val.i = val
    };
    return param_val;
}

esp_rmaker_param_val_t esp_rmaker_float(float val)
{
    esp_rmaker_param_val_t param_val = {
        .type = RMAKER_VAL_TYPE_FLOAT,
        .val.f = val
    };
    return param_val;
}

esp_rmaker_param_val_t esp_rmaker_str(const char *val)
{
    esp_rmaker_param_val_t param_val = {
        .type = RMAKER_VAL_TYPE_STRING,
        .val.s = (char *)val
    };
    return param_val;
}

esp_rmaker_param_val_t esp_rmaker_obj(const char *val)
{
    esp_rmaker_param_val_t param_val = {
        .type = RMAKER_VAL_TYPE_OBJECT,
        .val.s = (char *)val
    };
    return param_val;
}

esp_rmaker_param_val_t esp_rmaker_array(const char *val)
{
    esp_rmaker_param_val_t param_val = {
        .type = RMAKER_VAL_TYPE_ARRAY,
        .val.s = (char *)val
    };
    return param_val;
}

esp_err_t esp_rmaker_populate_params(char *buf, size_t *buf_len, uint8_t flags, bool reset_flags)
{
    esp_err_t err = ESP_OK;
    json_gen_str_t jstr;
    json_gen_str_start(&jstr, buf, *buf_len, NULL, NULL);
    json_gen_start_object(&jstr);
    _esp_rmaker_device_t *device = esp_rmaker_node_get_first_device(esp_rmaker_get_node());
    while (device) {
        bool device_added = false;
        _esp_rmaker_param_t *param = device->params;
        while (param) {
            if (!flags || (param->flags & flags)) {
                if (!device_added) {
                    json_gen_push_object(&jstr, device->name);
                    device_added = true;
                }
                esp_rmaker_report_value(&param->val, param->name, &jstr);
            }
            param = param->next;
        }
        if (device_added) {
            json_gen_pop_object(&jstr);
        }
        device = device->next;
    }
    if (json_gen_end_object(&jstr) < 0) {
        err = ESP_ERR_NO_MEM;
    }
    /* Resetting the flags after creating the JSON in order to handle cases wherein
     * memory has been insufficient and this same function would have to be called
     * again with a larger buffer.
     */
    if (err == ESP_OK) {
        device = esp_rmaker_node_get_first_device(esp_rmaker_get_node());
        while (device) {
            _esp_rmaker_param_t *param = device->params;
            while (param) {
                if (reset_flags) {
                    param->flags &= ~flags;
                }
                param = param->next;
            }
            device = device->next;
        }
    }
    int len = json_gen_str_end(&jstr);
    if (len == JSON_GEN_ERR_BUF_FULL) {
        /* Measure again so that the caller gets the required size */
        err = esp_rmaker_populate_params(NULL, buf_len, flags, false) == ESP_OK ? ESP_ERR_NO_MEM : ESP_FAIL;
    } else if (len < 0) {
        err = ESP_FAIL;
    } else {
        *buf_len = len;
    }
    return err;
}

/* This function does not use the node_params_buf since this is for external use
 * and we do not want __esp_rmaker_allocate_and_populate_params to overwrite
 * the buffer.
 */
char *esp_rmaker_get_node_params(void)
{
    size_t req_size = 0;
    /* Passing NULL pointer to find the required buffer size */
    esp_err_t err = esp_rmaker_populate_params(NULL, &req_size, 0, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get required size for Node params JSON.");
        return NULL;
    }
    /* Keeping some margin just in case some param value changes in between */
    req_size += RMAKER_PARAMS_SIZE_MARGIN;
    char *node_params = MEM_CALLOC_EXTRAM(1, req_size);
    if (!node_params) {
        ESP_LOGE(TAG, "Failed to allocate %lu bytes for Node params.", (unsigned long) req_size);
        return NULL;
    }
    err = esp_rmaker_populate_params(node_params, &req_size, 0, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to generate Node params JSON.");
        free(node_params);
        return NULL;
    }
    return node_params;
}

#ifdef CONFIG_ESP_RMAKER_ENABLE_PROV_LOCAL_CTRL
#ifdef CONFIG_ESP_RMAKER_PROV_LOCAL_CTRL_GET_FILTER
static bool param_filter_name_seen(const esp_rmaker_param_filter_t *filters, size_t count,
                                   const char *name)
{
    for (size_t i = 0; i < count; i++) {
        if (filters[i].name && strcmp(filters[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

static void param_filter_free_entry(esp_rmaker_param_filter_t *filter)
{
    free(filter->name);
    filter->name = NULL;
    if (filter->param_names) {
        for (size_t p = 0; p < filter->param_count; p++) {
            free(filter->param_names[p]);
            filter->param_names[p] = NULL;
        }
        free(filter->param_names);
        filter->param_names = NULL;
    }
    filter->param_count = 0;
}

/* Drop unknown or duplicate names. Strings that are skipped are freed here. */
static void param_filter_validate(esp_rmaker_param_filter_t *filters, size_t *filter_count)
{
    if (!filters || !filter_count) {
        return;
    }
    size_t out = 0;
    for (size_t i = 0; i < *filter_count; i++) {
        if (!filters[i].name || filters[i].name[0] == '\0') {
            param_filter_free_entry(&filters[i]);
            continue;
        }
        if (param_filter_name_seen(filters, out, filters[i].name)) {
            ESP_LOGW(TAG, "Duplicate device or service in get_params filter: %s", filters[i].name);
            param_filter_free_entry(&filters[i]);
            continue;
        }
        _esp_rmaker_device_t *device = (_esp_rmaker_device_t *)esp_rmaker_node_get_device_by_name(
                                           esp_rmaker_get_node(), filters[i].name);
        if (!device) {
            ESP_LOGW(TAG, "Unknown device or service in get_params filter: %s", filters[i].name);
            param_filter_free_entry(&filters[i]);
            continue;
        }
        if (filters[i].param_names) {
            size_t kept = 0;
            for (size_t p = 0; p < filters[i].param_count; p++) {
                char *pname = filters[i].param_names[p];
                filters[i].param_names[p] = NULL;
                if (!pname || pname[0] == '\0') {
                    free(pname);
                    continue;
                }
                bool dup = false;
                for (size_t q = 0; q < kept; q++) {
                    if (strcmp(pname, filters[i].param_names[q]) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (dup || !esp_rmaker_device_get_param_by_name((esp_rmaker_device_t *)device, pname)) {
                    ESP_LOGW(TAG, "%s param %s on %s", dup ? "Duplicate" : "Unknown", pname, filters[i].name);
                    free(pname);
                    continue;
                }
                filters[i].param_names[kept++] = pname;
            }
            filters[i].param_count = kept;
            if (kept == 0) {
                ESP_LOGW(TAG, "No known params for %s after filter", filters[i].name);
                free(filters[i].param_names);
                filters[i].param_names = NULL;
                param_filter_free_entry(&filters[i]);
                continue;
            }
        }
        if (out != i) {
            filters[out] = filters[i];
            memset(&filters[i], 0, sizeof(filters[i]));
        }
        out++;
    }
    *filter_count = out;
}

static esp_err_t esp_rmaker_populate_filtered_params(char *buf, size_t *buf_len,
                                                     const esp_rmaker_param_filter_t *filters,
                                                     size_t filter_count)
{
    esp_err_t err = ESP_OK;
    json_gen_str_t jstr;
    json_gen_str_start(&jstr, buf, *buf_len, NULL, NULL);
    json_gen_start_object(&jstr);
    for (size_t i = 0; i < filter_count; i++) {
        _esp_rmaker_device_t *device = (_esp_rmaker_device_t *)esp_rmaker_node_get_device_by_name(
                                           esp_rmaker_get_node(), filters[i].name);
        if (!device) {
            return ESP_FAIL;
        }
        json_gen_push_object(&jstr, device->name);
        if (!filters[i].param_names) {
            _esp_rmaker_param_t *param = device->params;
            while (param) {
                esp_rmaker_report_value(&param->val, param->name, &jstr);
                param = param->next;
            }
        } else {
            for (size_t p = 0; p < filters[i].param_count; p++) {
                _esp_rmaker_param_t *param = (_esp_rmaker_param_t *)esp_rmaker_device_get_param_by_name(
                                                 (esp_rmaker_device_t *)device, filters[i].param_names[p]);
                if (!param) {
                    return ESP_FAIL;
                }
                esp_rmaker_report_value(&param->val, param->name, &jstr);
            }
        }
        json_gen_pop_object(&jstr);
    }
    if (json_gen_end_object(&jstr) < 0) {
        err = ESP_ERR_NO_MEM;
    }
    int len = json_gen_str_end(&jstr);
    if (len == JSON_GEN_ERR_BUF_FULL) {
        err = esp_rmaker_populate_filtered_params(NULL, buf_len, filters, filter_count) == ESP_OK ?
              ESP_ERR_NO_MEM : ESP_FAIL;
    } else if (len < 0) {
        err = ESP_FAIL;
    } else {
        *buf_len = len;
    }
    return err;
}

esp_err_t esp_rmaker_get_filtered_node_params(esp_rmaker_param_filter_t *filters,
                                              size_t filter_count, char **out_json)
{
    esp_err_t err;

    if (!out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;
    param_filter_validate(filters, &filter_count);
    if (filter_count == 0) {
        char *empty = MEM_CALLOC_EXTRAM(1, 3);
        if (!empty) {
            return ESP_ERR_NO_MEM;
        }
        strcpy(empty, "{}");
        *out_json = empty;
        return ESP_OK;
    }
    size_t req_size = 0;
    err = esp_rmaker_populate_filtered_params(NULL, &req_size, filters, filter_count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to measure filtered params JSON");
        return err;
    }
    req_size += RMAKER_PARAMS_SIZE_MARGIN;
    char *buf = MEM_CALLOC_EXTRAM(1, req_size);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    err = esp_rmaker_populate_filtered_params(buf, &req_size, filters, filter_count);
    if (err == ESP_ERR_NO_MEM) {
        free(buf);
        req_size += RMAKER_PARAMS_SIZE_MARGIN;
        buf = MEM_CALLOC_EXTRAM(1, req_size);
        if (!buf) {
            return ESP_ERR_NO_MEM;
        }
        err = esp_rmaker_populate_filtered_params(buf, &req_size, filters, filter_count);
    }
    if (err != ESP_OK) {
        free(buf);
        ESP_LOGE(TAG, "Failed to generate filtered params JSON");
        return err;
    }
    *out_json = buf;
    return ESP_OK;
}
#endif /* CONFIG_ESP_RMAKER_PROV_LOCAL_CTRL_GET_FILTER */
#endif /* CONFIG_ESP_RMAKER_ENABLE_PROV_LOCAL_CTRL */

static char * esp_rmaker_param_get_buf(size_t size)
{
    static char *s_node_params_buf;
    static size_t s_param_buf_size;
    /* If received size is 0, we will just return the pointer to the buffer */
    if (size == 0) {
        return s_node_params_buf;
    }
    /* If s_param_buf_size is not 0, it means that a buffer was already allocated.
     * If the requested "size" is not the same as the existing s_param_buf_size,
     * we need to free existing buffer.
     */
    if ((s_param_buf_size != 0) && (s_param_buf_size != size)) {
        ESP_LOGD(TAG, "Freeing s_node_params_buf of size %lu", (unsigned long) s_param_buf_size);
        free(s_node_params_buf);
        s_node_params_buf = NULL;
    }
    if (!s_node_params_buf) {
        ESP_LOGD(TAG, "Allocating s_node_params_buf for size %lu.", (unsigned long) size);
        s_node_params_buf = MEM_CALLOC_EXTRAM(1, size);
        if (!s_node_params_buf) {
            ESP_LOGE(TAG, "Failed to allocate %lu bytes for Node params.", (unsigned long) size);
            s_param_buf_size = 0;
            return NULL;
        }
        s_param_buf_size = size;
    }
    return s_node_params_buf;
}

static esp_err_t esp_rmaker_allocate_and_populate_params(uint8_t flags, bool reset_flags)
{
    char *node_params_buf = esp_rmaker_param_get_buf(max_node_params_size);
    if (!node_params_buf) {
        return ESP_ERR_NO_MEM;
    }
    /* Typically, max_node_params_size should be sufficient for the parameters */
    size_t req_size = max_node_params_size;
    esp_err_t err = esp_rmaker_populate_params(node_params_buf, &req_size, flags, reset_flags);
    /* If the max_node_params_size was insufficient, we will re-allocate new buffer */
    if (err == ESP_ERR_NO_MEM) {
        ESP_LOGW(TAG, "%lu bytes not sufficient for Node params. Reallocating %lu bytes.",
                (unsigned long) max_node_params_size, (unsigned long) req_size + RMAKER_PARAMS_SIZE_MARGIN);
        max_node_params_size = req_size + RMAKER_PARAMS_SIZE_MARGIN; /* Keeping some margin since paramater value size can change */
        node_params_buf = esp_rmaker_param_get_buf(max_node_params_size);
        if (!node_params_buf) {
            return ESP_ERR_NO_MEM;
        }
        req_size = max_node_params_size;
        err = esp_rmaker_populate_params(node_params_buf, &req_size, flags, reset_flags);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to populate node parameters.");
        }
    }
    return err;
}

static esp_err_t esp_rmaker_report_param_internal(uint8_t flags)
{
    esp_err_t err = esp_rmaker_allocate_and_populate_params(flags, true);
    if (err == ESP_OK) {
        /* Just checking if there are indeed any params to report by comparing with a decent enough
         * length as even the smallest possible data, Eg. '{"D":{"P":1}}' will be >= 13 bytes.
         */
        char *node_params_buf = esp_rmaker_param_get_buf(0);
        if (strlen(node_params_buf) >= RMAKER_MIN_VALID_PARAMS_SIZE) {
            if (flags == RMAKER_PARAM_FLAG_VALUE_CHANGE) {
                if (active_group_id) {
                    /* Use group-specific topic */
                    snprintf(publish_topic, sizeof(publish_topic), "node/%s/%s/%s",
                            esp_rmaker_get_node_id(), NODE_PARAMS_LOCAL_TOPIC_SUFFIX, active_group_id);
                } else {
                    /* Use default topic */
                    esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic),
                            NODE_PARAMS_LOCAL_TOPIC_SUFFIX, NODE_PARAMS_LOCAL_TOPIC_RULE);
                }
                ESP_LOGI(TAG, "Reporting params: %s", node_params_buf);
            } else if (flags == RMAKER_PARAM_FLAG_VALUE_NOTIFY) {
                esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic),
                        NODE_PARAMS_ALERT_TOPIC_SUFFIX, NODE_PARAMS_ALERT_TOPIC_RULE);
                ESP_LOGI(TAG, "Notifying params: %s", node_params_buf);
            }

            if (esp_rmaker_params_mqtt_init_done) {
                esp_rmaker_mqtt_publish(publish_topic, node_params_buf, strlen(node_params_buf), RMAKER_MQTT_QOS1, NULL);
            } else if (!esp_rmaker_is_local_only()) {
                ESP_LOGW(TAG, "Not reporting params since params mqtt not initialized yet.");
            }
        }
        return ESP_OK;
    }
    return err;
}

esp_err_t esp_rmaker_report_updated_params(void)
{
    return esp_rmaker_report_param_internal(RMAKER_PARAM_FLAG_VALUE_CHANGE);
}

static esp_err_t esp_rmaker_device_set_params(_esp_rmaker_device_t *device, jparse_ctx_t *jptr, esp_rmaker_req_src_t src)
{
    _esp_rmaker_param_t *param = device->params;
    esp_rmaker_param_write_req_t *write_req = MEM_CALLOC_EXTRAM(device->param_count, sizeof(esp_rmaker_param_write_req_t));
    if (!write_req) {
        ESP_LOGE(TAG, "Could not allocate memory for set params.");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;

    uint8_t num_param = 0;
    while (param) {
        bool param_found = false;
        switch(param->val.type) {
            case RMAKER_VAL_TYPE_BOOLEAN:
                if (json_obj_get_bool(jptr, param->name, &write_req[num_param].val.val.b) == 0) {
                    write_req[num_param].param = (esp_rmaker_param_t *)param;
                    write_req[num_param].val.type = RMAKER_VAL_TYPE_BOOLEAN;
                    param_found = true;
                }
                break;
            case RMAKER_VAL_TYPE_INTEGER:
                if (json_obj_get_int(jptr, param->name, &write_req[num_param].val.val.i) == 0) {
                    write_req[num_param].param = (esp_rmaker_param_t *)param;
                    write_req[num_param].val.type = RMAKER_VAL_TYPE_INTEGER;
                    param_found = true;
                }
                break;
            case RMAKER_VAL_TYPE_FLOAT:
                if (json_obj_get_float(jptr, param->name, &write_req[num_param].val.val.f) == 0) {
                    write_req[num_param].param = (esp_rmaker_param_t *)param;
                    write_req[num_param].val.type = RMAKER_VAL_TYPE_FLOAT;
                    param_found = true;
                }
                break;
            case RMAKER_VAL_TYPE_STRING: {
                int val_size = 0;
                if (json_obj_get_strlen(jptr, param->name, &val_size) == 0) {
                    val_size++; /* For NULL termination */
                    write_req[num_param].val.val.s = MEM_CALLOC_EXTRAM(1, val_size);
                    if (!write_req[num_param].val.val.s) {
                        err = ESP_ERR_NO_MEM;
                        goto set_params_free;
                    }
                    json_obj_get_string(jptr, param->name, write_req[num_param].val.val.s, val_size);
                    write_req[num_param].param = (esp_rmaker_param_t *)param;
                    write_req[num_param].val.type = RMAKER_VAL_TYPE_STRING;
                    param_found = true;
                }
                break;
            }
            case RMAKER_VAL_TYPE_OBJECT: {
                int val_size = 0;
                if (json_obj_get_object_strlen(jptr, param->name, &val_size) == 0) {
                    val_size++; /* For NULL termination */
                    write_req[num_param].val.val.s = MEM_CALLOC_EXTRAM(1, val_size);
                    if (!write_req[num_param].val.val.s) {
                        err = ESP_ERR_NO_MEM;
                        goto set_params_free;
                    }
                    json_obj_get_object_str(jptr, param->name, write_req[num_param].val.val.s, val_size);
                    write_req[num_param].param = (esp_rmaker_param_t *)param;
                    write_req[num_param].val.type = RMAKER_VAL_TYPE_OBJECT;
                    param_found = true;
                }
                break;
            }
            case RMAKER_VAL_TYPE_ARRAY: {
                int val_size = 0;
                if (json_obj_get_array_strlen(jptr, param->name, &val_size) == 0) {
                    val_size++; /* For NULL termination */
                    write_req[num_param].val.val.s = MEM_CALLOC_EXTRAM(1, val_size);
                    if (!write_req[num_param].val.val.s) {
                        err = ESP_ERR_NO_MEM;
                        goto set_params_free;
                    }
                    json_obj_get_array_str(jptr, param->name, write_req[num_param].val.val.s, val_size);
                    write_req[num_param].param = (esp_rmaker_param_t *)param;
                    write_req[num_param].val.type = RMAKER_VAL_TYPE_ARRAY;
                    param_found = true;
                }
                break;
            }
            default:
                break;
        }
        if (param_found) {
            num_param++;
        }
        param = param->next;
    }
    ESP_LOGI(TAG, "Found %d params in write request for %s", num_param, device->name);
    if (device->bulk_write_cb) {
        esp_rmaker_write_ctx_t ctx = {
            .src = src,
        };
        if (device->bulk_write_cb((esp_rmaker_device_t *)device, (const esp_rmaker_param_write_req_t *)write_req,
                    num_param, device->priv_data, &ctx) != ESP_OK) {
            ESP_LOGE(TAG, "Remote update for device %s failed", device->name);
        } else {
            /* Skip MQTT reporting for command response source - it will be returned in response */
            if (src != ESP_RMAKER_REQ_SRC_CMD_RESP) {
                esp_rmaker_report_updated_params();
            }
        }
    }
set_params_free:
    /* Free all values which are allocated on heap */
    for (int i = 0; i < num_param; i++) {
        if ((write_req[i].val.type == RMAKER_VAL_TYPE_STRING) || (write_req[i].val.type == RMAKER_VAL_TYPE_OBJECT ||
                    (write_req[i].val.type == RMAKER_VAL_TYPE_ARRAY))) {
            if (write_req[i].val.val.s) {
                free(write_req[i].val.val.s);
            }
        }
    }
    if (write_req) {
        free(write_req);
    }
    return err;
}

esp_err_t esp_rmaker_handle_set_params(char *data, size_t data_len, esp_rmaker_req_src_t src)
{
    /* json_parser rejects a NUL inside the given length */
    if (data && data_len > 0 && data[data_len - 1] == '\0') {
        data_len--;
    }
    ESP_LOGI(TAG, "Received params: %.*s", (int) data_len, data);
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, data, data_len) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_device_t *device = esp_rmaker_node_get_first_device(esp_rmaker_get_node());
    while (device) {
        if (json_obj_get_object(&jctx, device->name) == 0) {
            esp_rmaker_device_set_params(device, &jctx, src);
            json_obj_leave_object(&jctx);
        }
        device = device->next;
    }
    json_parse_end(&jctx);
    return ESP_OK;
}

static void esp_rmaker_set_params_callback(const char *topic, void *payload, size_t payload_len, void *priv_data)
{
    esp_rmaker_handle_set_params((char *)payload, payload_len, ESP_RMAKER_REQ_SRC_CLOUD);
}

static esp_err_t esp_rmaker_register_for_set_params(void)
{
    char subscribe_topic[MQTT_TOPIC_BUFFER_SIZE];
    snprintf(subscribe_topic, sizeof(subscribe_topic), "node/%s/%s",
                esp_rmaker_get_node_id(), NODE_PARAMS_REMOTE_TOPIC_SUFFIX);
    esp_err_t err = esp_rmaker_mqtt_subscribe(subscribe_topic, esp_rmaker_set_params_callback, RMAKER_MQTT_QOS1, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to subscribe to %s. Error %d", subscribe_topic, err);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t esp_rmaker_register_for_group_params(const char *group_id)
{
    /* First unsubscribe from existing group topic if any */
    if (active_group_id) {
        char old_topic[MQTT_TOPIC_BUFFER_SIZE];
        snprintf(old_topic, sizeof(old_topic), "node/%s/%s/%s",
                esp_rmaker_get_node_id(), NODE_PARAMS_REMOTE_TOPIC_SUFFIX, active_group_id);
        esp_err_t err = esp_rmaker_mqtt_unsubscribe(old_topic);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to unsubscribe from old group topic %s. Error %d", old_topic, err);
        } else {
            ESP_LOGI(TAG, "Unsubscribed from old group topic: %s", old_topic);
        }
        free(active_group_id);
        active_group_id = NULL;
    }
    esp_rmaker_store_group_id(group_id);

    /* Check if group_id is empty or NULL - just clear stored group_id */
    /* No need to subscribe to default topic as we're already subscribed via esp_rmaker_register_for_set_params() */
    if (group_id && strlen(group_id) > 0) {
        active_group_id = strdup(group_id);
        if (!active_group_id) {
            ESP_LOGE(TAG, "Failed to allocate memory for group_id, continuing with subscription");
            /* Continue execution - subscription is more critical than storing the ID */
        }
        char subscribe_topic[MQTT_TOPIC_BUFFER_SIZE];
        snprintf(subscribe_topic, sizeof(subscribe_topic), "node/%s/%s/%s",
                 esp_rmaker_get_node_id(), NODE_PARAMS_REMOTE_TOPIC_SUFFIX, group_id);
        esp_err_t err = esp_rmaker_mqtt_subscribe(subscribe_topic, esp_rmaker_set_params_callback, RMAKER_MQTT_QOS1, NULL);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to subscribe to group topic %s. Error %d", subscribe_topic, err);
            return ESP_FAIL;
        }
    }

    /* Update connectivity service LWT if enabled */
    if (esp_rmaker_connectivity_is_enabled()) {
        esp_rmaker_connectivity_update_lwt(group_id);
    }

    return ESP_OK;
}

/* Return str JSON-escaped without quotes, the form in which string params are stored in NVS */
static char *esp_rmaker_param_escape_str(const char *str)
{
    size_t len = strlen(str);
    int escaped_len = json_gen_escape_string(str, len, NULL, 0);
    if (escaped_len < 0) {
        return NULL;
    }
    char *escaped = MEM_ALLOC_EXTRAM(escaped_len + 1);
    if (!escaped) {
        return NULL;
    }
    if (json_gen_escape_string(str, len, escaped, escaped_len + 1) < 0) {
        free(escaped);
        return NULL;
    }
    return escaped;
}

/* buf holds len bytes of stored text at buf + 1, with a spare byte on each side.
 * Return the value: a decoded string in a new buffer, else the text moved to the start of buf. */
static char *esp_rmaker_param_load_str(char *buf, size_t len, bool decode)
{
    char *text = buf + 1;
    if (decode && memchr(text, '\\', len)) {
        /* Parse "<text>" in place as a JSON string */
        buf[0] = '"';
        text[len] = '"';
        char *decoded = NULL;
        int decoded_len = 0;
        jparse_ctx_t jctx;
        if (json_parse_start(&jctx, buf, len + 2) == 0) {
            if ((json_root_get_strlen(&jctx, &decoded_len) == 0) &&
                    ((decoded = MEM_CALLOC_EXTRAM(1, decoded_len + 1)) != NULL) &&
                    (json_root_get_string(&jctx, decoded, decoded_len + 1) != 0)) {
                free(decoded);
                decoded = NULL;
            }
            json_parse_end(&jctx);
        }
        if (decoded) {
            free(buf);
            return decoded;
        }
        /* Keep the text as is, as firmware may have stored it raw */
    }
    memmove(buf, text, len);
    buf[len] = '\0';
    return buf;
}

esp_err_t esp_rmaker_param_get_stored_value(_esp_rmaker_param_t *param, esp_rmaker_param_val_t *val)
{
    if (!param || !param->parent || !val) {
        return ESP_FAIL;
    }
    nvs_handle handle;
    esp_err_t err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, param->parent->name, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    if ((param->val.type == RMAKER_VAL_TYPE_STRING) || (param->val.type == RMAKER_VAL_TYPE_OBJECT) ||
                (param->val.type == RMAKER_VAL_TYPE_ARRAY)) {
        /* Leave a spare byte on each side of the text for esp_rmaker_param_load_str() */
        size_t len = 0;
        char *s_val = NULL;
        if ((err = nvs_get_blob(handle, param->name, NULL, &len)) == ESP_OK) {
            ESP_LOGD(TAG, "nvs_get_blob: %s, len: %d", param->name, len);
            s_val = MEM_CALLOC_EXTRAM(1, len + 2);
            if (s_val) {
                nvs_get_blob(handle, param->name, s_val + 1, &len);
            }
        } else if ((err = nvs_get_str(handle, param->name, NULL, &len)) == ESP_OK) {
            ESP_LOGD(TAG, "nvs_get_str: %s, len: %d", param->name, len);
            /* In order to be compatible with the previous nvs_set_str() */
            s_val = MEM_CALLOC_EXTRAM(1, len + 1);
            if (s_val) {
                nvs_get_str(handle, param->name, s_val + 1, &len);
                len = strlen(s_val + 1);
            }
        }
        if (err == ESP_OK) {
            if (!s_val) {
                err = ESP_ERR_NO_MEM;
            } else {
                val->type = param->val.type;
                val->val.s = esp_rmaker_param_load_str(s_val, len, param->val.type == RMAKER_VAL_TYPE_STRING);
            }
        }
    } else {
        size_t len = sizeof(esp_rmaker_param_val_t);
        err = nvs_get_blob(handle, param->name, val, &len);
    }
    nvs_close(handle);
    return err;
}

esp_err_t esp_rmaker_param_store_value(_esp_rmaker_param_t *param)
{
    if (!param || !param->parent) {
        return ESP_FAIL;
    }
    nvs_handle handle;
    esp_err_t err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, param->parent->name, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    if ((param->val.type == RMAKER_VAL_TYPE_STRING) || (param->val.type == RMAKER_VAL_TYPE_OBJECT) ||
                (param->val.type == RMAKER_VAL_TYPE_ARRAY)) {
        /* Store only if value is not NULL */
        if (param->val.val.s) {
            const char *s_val = param->val.val.s;
            char *escaped = NULL;
            if (param->val.type == RMAKER_VAL_TYPE_STRING) {
                escaped = esp_rmaker_param_escape_str(s_val);
                if (escaped) {
                    s_val = escaped;
                } else {
                    ESP_LOGW(TAG, "Failed to escape %s.%s. Storing it as is.", param->parent->name, param->name);
                }
            }
            err = nvs_set_blob(handle, param->name, s_val, strlen(s_val));
            nvs_commit(handle);
            free(escaped);
        } else {
            err = ESP_OK;
        }
    } else {
        err = nvs_set_blob(handle, param->name, &param->val, sizeof(esp_rmaker_param_val_t));
        nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

esp_rmaker_param_val_t *esp_rmaker_param_get_val(esp_rmaker_param_t *param)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return NULL;
    }
    return &((_esp_rmaker_param_t *)param)->val;
}

esp_err_t esp_rmaker_param_delete(const esp_rmaker_param_t *param)
{
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (_param) {
        if (_param->name) {
            free(_param->name);
        }
        if (_param->type) {
            free(_param->type);
        }
        if (_param->ui_type) {
            free(_param->ui_type);
        }
        if ((_param->val.type == RMAKER_VAL_TYPE_STRING) || (_param->val.type == RMAKER_VAL_TYPE_OBJECT) ||
                (_param->val.type == RMAKER_VAL_TYPE_ARRAY)) {
            if (_param->val.val.s) {
                free(_param->val.val.s);
            }
        }
        free(_param);
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

esp_rmaker_param_t *esp_rmaker_param_create(const char *param_name, const char *type,
        esp_rmaker_param_val_t val, uint8_t properties)
{
    if (!param_name) {
        ESP_LOGE(TAG, "Param name is mandatory");
        return NULL;
    }
    if ((properties & PROP_FLAG_TIME_SERIES) && (properties & PROP_FLAG_SIMPLE_TIME_SERIES)) {
        ESP_LOGE(TAG, "A paramater cannot have both, PROP_FLAG_TIME_SERIES and PROP_FLAG_SIMPLE_TIME_SERIES.");
        return NULL;
    }
    if (properties & PROP_FLAG_TIME_SERIES) {
        if ((val.type == RMAKER_VAL_TYPE_ARRAY) || (val.type == RMAKER_VAL_TYPE_OBJECT)) {
            ESP_LOGE(TAG, "PROP_FLAG_TIME_SERIES not allowed for array/object param types.");
            return NULL;
        }
    }
    _esp_rmaker_param_t *param = MEM_CALLOC_EXTRAM(1, sizeof(_esp_rmaker_param_t));
    if (!param) {
        ESP_LOGE(TAG, "Failed to allocate memory for param %s", param_name);
        return NULL;
    }
    param->name = strdup(param_name);
    if (!param->name) {
        ESP_LOGE(TAG, "Failed to allocate memory for name for param %s.", param_name);
        goto param_create_err;
    }
    if (type) {
        param->type = strdup(type);
        if (!param->type) {
            ESP_LOGE(TAG, "Failed to allocate memory for type for param %s.", param_name);
            goto param_create_err;
        }
    }
    param->val.type = val.type;
    param->prop_flags = properties;
    param->ttl_days = 0; /* Initialize TTL days to 0 */
    if ((val.type == RMAKER_VAL_TYPE_STRING) || (val.type == RMAKER_VAL_TYPE_OBJECT) ||
                (val.type == RMAKER_VAL_TYPE_ARRAY)) {
        if (val.val.s) {
             param->val.val.s = strdup(val.val.s);
             if (!param->val.val.s) {
                 ESP_LOGE(TAG, "Failed to allocate memory for the value of param %s.", param_name);
             }
        }
    } else {
        param->val.val = val.val;
    }
    if (((properties & PROP_FLAG_TIME_SERIES) || (properties & PROP_FLAG_SIMPLE_TIME_SERIES)) &&
            !esp_rmaker_is_local_only()) {
        /* Time series params will require time sync */
        esp_rmaker_time_sync_init(NULL);
    }
    return (esp_rmaker_param_t *)param;

param_create_err:
    esp_rmaker_param_delete((esp_rmaker_param_t *)param);
    return NULL;
}

esp_err_t esp_rmaker_param_add_bounds(const esp_rmaker_param_t *param,
    esp_rmaker_param_val_t min, esp_rmaker_param_val_t max, esp_rmaker_param_val_t step)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if ((_param->val.type != RMAKER_VAL_TYPE_INTEGER) && (_param->val.type != RMAKER_VAL_TYPE_FLOAT)) {
        ESP_LOGE(TAG, "Only integer and float params can have bounds.");
        return ESP_ERR_INVALID_ARG;
    }
    if ((min.type != _param->val.type) || (max.type != _param->val.type) || (step.type != _param->val.type)) {
        ESP_LOGE(TAG, "Cannot set bounds for %s because of value type mismatch.", _param->name);
        return ESP_ERR_INVALID_ARG;
    }
    esp_rmaker_param_bounds_t *bounds = MEM_CALLOC_EXTRAM(1, sizeof(esp_rmaker_param_bounds_t));
    if (!bounds) {
        ESP_LOGE(TAG, "Failed to allocate memory for parameter bounds.");
        return ESP_ERR_NO_MEM;
    }
    bounds->min = min;
    bounds->max = max;
    bounds->step = step;
    if (_param->bounds) {
        free(_param->bounds);
    }
    _param->bounds = bounds;
    return ESP_OK;
}

esp_err_t esp_rmaker_param_add_simple_time_series_ttl(const esp_rmaker_param_t *param, uint16_t ttl_days)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (!(_param->prop_flags & PROP_FLAG_SIMPLE_TIME_SERIES)) {
        ESP_LOGE(TAG, "TTL can only be set for parameters with PROP_FLAG_SIMPLE_TIME_SERIES flag.");
        return ESP_ERR_INVALID_ARG;
    }
    if (ttl_days == 0) {
        ESP_LOGE(TAG, "TTL days must be a positive value.");
        return ESP_ERR_INVALID_ARG;
    }

    _param->ttl_days = ttl_days;
    return ESP_OK;
}

esp_err_t esp_rmaker_param_add_valid_str_list(const esp_rmaker_param_t *param, const char *strs[], uint8_t count)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (_param->val.type != RMAKER_VAL_TYPE_STRING) {
        ESP_LOGE(TAG, "Only string params can have valid strings array.");
        return ESP_ERR_INVALID_ARG;
    }
    esp_rmaker_param_valid_str_list_t *valid_str_list = MEM_CALLOC_EXTRAM(1, sizeof(esp_rmaker_param_valid_str_list_t));
    if (!valid_str_list) {
        ESP_LOGE(TAG, "Failed to allocate memory for valid strings array.");
        return ESP_ERR_NO_MEM;
    }
    valid_str_list->str_list = strs;
    valid_str_list->str_list_cnt = count;
    if (_param->valid_str_list) {
        free(_param->valid_str_list);
    }
    _param->valid_str_list = valid_str_list;
  return ESP_OK;
}

esp_err_t esp_rmaker_param_add_array_max_count(const esp_rmaker_param_t *param, int count)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (_param->val.type != RMAKER_VAL_TYPE_ARRAY) {
        ESP_LOGE(TAG, "Only array params can have max count.");
        return ESP_ERR_INVALID_ARG;
    }
    esp_rmaker_param_bounds_t *bounds = MEM_CALLOC_EXTRAM(1, sizeof(esp_rmaker_param_bounds_t));
    if (!bounds) {
        ESP_LOGE(TAG, "Failed to allocate memory for parameter bounds.");
        return ESP_ERR_NO_MEM;
    }
    bounds->max = esp_rmaker_int(count);
    if (_param->bounds) {
        free(_param->bounds);
    }
    _param->bounds = bounds;
    return ESP_OK;
}

esp_err_t esp_rmaker_param_add_ui_type(const esp_rmaker_param_t *param, const char *ui_type)
{
    if (!param || !ui_type) {
        ESP_LOGE(TAG, "Param handle or UI type cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (_param->ui_type) {
        free(_param->ui_type);
    }
    if ((_param->ui_type = strdup(ui_type)) != NULL ) {
        return ESP_OK;
    } else {
        return ESP_ERR_NO_MEM;
    }
}

esp_err_t esp_rmaker_param_update(const esp_rmaker_param_t *param, esp_rmaker_param_val_t val)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (_param->val.type != val.type) {
        ESP_LOGE(TAG, "New param value type not same as the existing one.");
        return ESP_ERR_INVALID_ARG;
    }
    switch (_param->val.type) {
        case RMAKER_VAL_TYPE_STRING:
        case RMAKER_VAL_TYPE_OBJECT:
        case RMAKER_VAL_TYPE_ARRAY: {
            char *new_val = NULL;
            if (val.val.s) {
                new_val = strdup(val.val.s);
                if (!new_val) {
                    return ESP_FAIL;
                }
            }
            if (_param->val.val.s) {
                free(_param->val.val.s);
            }
            _param->val.val.s = new_val;
            break;
        }
        case RMAKER_VAL_TYPE_INTEGER:
            int moduo = val.val.i%_param->bounds->step.val.i;
            if(moduo == 0) {                
                _param->val.val = val.val;
            }else{
                if(moduo <= _param->bounds->step.val.i/2) {
                    _param->val.val.i = val.val.i - moduo;
                } else {
                    _param->val.val.i = val.val.i + _param->bounds->step.val.i-moduo;
                }                
                ESP_LOGW(TAG, "Value moduo isn't zero. Setting near value.");
            }            
            break;
        case RMAKER_VAL_TYPE_BOOLEAN:
        case RMAKER_VAL_TYPE_FLOAT:
            _param->val.val = val.val;
            break;
        default:
            return ESP_ERR_INVALID_ARG;
    }
    _param->flags |= RMAKER_PARAM_FLAG_VALUE_CHANGE;
    if (_param->prop_flags & PROP_FLAG_PERSIST) {
        esp_rmaker_param_store_value(_param);
    }
    return ESP_OK;
}

static esp_err_t __esp_rmaker_param_report_time_series_records(json_gen_str_t *jptr, const _esp_rmaker_param_t *param)
{
    json_gen_start_object(jptr);
    time_t current_timestamp = 0;
    time(&current_timestamp);
    json_gen_obj_set_int(jptr, "t", (int)current_timestamp);
    esp_rmaker_report_value(&param->val, "v", jptr);
    json_gen_end_object(jptr);
    return ESP_OK;
}


static esp_err_t __esp_rmaker_param_report_time_series(json_gen_str_t *jptr, const esp_rmaker_param_t *param)
{
    json_gen_start_object(jptr);
    char param_name[MAX_TS_DATA_PARAM_NAME];
    if (!param) {
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    _esp_rmaker_device_t *device = _param->parent;
    if (!device) {
        return ESP_FAIL;
    }
    snprintf(param_name, sizeof(param_name), "%s.%s", device->name, _param->name);
    json_gen_obj_set_string(jptr, "name", param_name);
    if (_param->type) {
        json_gen_obj_set_string(jptr, "type", _param->type);
    }
    esp_rmaker_report_data_type( _param->val.type, "dt", jptr);
    json_gen_push_array(jptr, "records");
    __esp_rmaker_param_report_time_series_records(jptr, _param);
    json_gen_pop_array(jptr);
    json_gen_end_object(jptr);
    return ESP_OK;
}

static esp_err_t esp_rmaker_param_report_time_series(const esp_rmaker_param_t *param)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    if (!((_esp_rmaker_param_t *)param)->parent) {
        ESP_LOGE(TAG, "Param \"%s\" has not been added to any device.", ((_esp_rmaker_param_t *)param)->name);
        return ESP_FAIL;
    }
    if (esp_rmaker_time_check() != true) {
        ESP_LOGE(TAG, "Current time not yet available. Cannot report time series data.");
        return ESP_ERR_INVALID_STATE;
    }
    /* node_params_buf will be NULL during the first publish */
    char * node_params_buf = esp_rmaker_param_get_buf(max_node_params_size);
    if (!node_params_buf) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err;
    json_gen_str_t jstr;
    int buf_len = max_node_params_size;
    json_gen_str_start(&jstr, node_params_buf, buf_len, NULL, NULL);
    json_gen_start_object(&jstr);
    json_gen_obj_set_string(&jstr, "ts_data_version", TS_DATA_VERSION);
    json_gen_push_array(&jstr, "ts_data");
    if ((err = __esp_rmaker_param_report_time_series(&jstr, param)) != ESP_OK) {
        return err;
    }
    json_gen_pop_array(&jstr);
    json_gen_end_object(&jstr);
    json_gen_str_end(&jstr);
    esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic), TIME_SERIES_DATA_TOPIC_SUFFIX, TIME_SERIES_DATA_TOPIC_RULE);
    if (esp_rmaker_params_mqtt_init_done) {
        _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
        _esp_rmaker_device_t *_device = _param->parent;
        ESP_LOGI(TAG, "Reporting Time Series Data for %s.%s", _device->name, _param->name);
        esp_rmaker_mqtt_publish(publish_topic, node_params_buf, strlen(node_params_buf), RMAKER_MQTT_QOS1, NULL);
    }
    return ESP_OK;
}

/* Add this helper function before both simple time series functions */
static esp_err_t esp_rmaker_simple_ts_data_report_internal(
    const esp_rmaker_param_t *param,
    const esp_rmaker_param_val_t *val,  /* Optional (NULL to use param's current value) */
    int timestamp,                      /* 0 to use current time */
    uint16_t ttl_days,                  /* 0 to omit TTL field */
    bool update_param)                  /* Whether to update param value with val */
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    _esp_rmaker_device_t *_device = _param->parent;
    if (!_device) {
        ESP_LOGE(TAG, "Param \"%s\" has not been added to any device.", _param->name);
        return ESP_FAIL;
    }
    /* Update param value if requested */
    if (update_param && val) {
        esp_err_t err = esp_rmaker_param_update(param, *val);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to update parameter value locally.");
            return err;
        }
    }
    /* Check that time is available if needed */
    if (timestamp == 0 && esp_rmaker_time_check() != true) {
        ESP_LOGE(TAG, "Current time not yet available. Cannot report time series data.");
        return ESP_ERR_INVALID_STATE;
    }
    /* Determine value to use */
    const esp_rmaker_param_val_t *report_val = val ? val : &_param->val;
    /* Get buffer for the JSON payload */
    char *node_params_buf = esp_rmaker_param_get_buf(max_node_params_size);
    if (!node_params_buf) {
        return ESP_ERR_NO_MEM;
    }
    /* Generate JSON payload */
    json_gen_str_t jstr;
    int buf_len = max_node_params_size;
    json_gen_str_start(&jstr, node_params_buf, buf_len, NULL, NULL);
    json_gen_start_object(&jstr);
    /* Add parameter name */
    char param_name[MAX_TS_DATA_PARAM_NAME];
    snprintf(param_name, sizeof(param_name), "%s.%s", _device->name, _param->name);
    json_gen_obj_set_string(&jstr, "name", param_name);
    /* Add type if available */
    if (_param->type) {
        json_gen_obj_set_string(&jstr, "type", _param->type);
    }
    /* Add data type */
    esp_rmaker_report_data_type(report_val->type, "dt", &jstr);
    /* Add timestamp */
    if (timestamp == 0) {
        time_t current_time;
        time(&current_time);
        timestamp = (int)current_time;
    }
    json_gen_obj_set_int(&jstr, "t", timestamp);
    /* Add value */
    esp_rmaker_report_value(report_val, "v", &jstr);
    /* Add TTL in days if provided or set in param */
    uint16_t ttl = ttl_days > 0 ? ttl_days : _param->ttl_days;
    if (ttl > 0) {
        json_gen_obj_set_int(&jstr, "d", ttl);
    }
    json_gen_end_object(&jstr);
    json_gen_str_end(&jstr);
    /* Create MQTT topic and publish the data */
    esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic),
                                SIMPLE_TS_DATA_TOPIC_SUFFIX, SIMPLE_TS_DATA_TOPIC_RULE);
    /* Publish the data if MQTT is initialized */
    if (esp_rmaker_params_mqtt_init_done) {
        const char *function_name = update_param ? "Directly reporting" : "Reporting";
        ESP_LOGI(TAG, "%s Simple TS data: %s", function_name, node_params_buf);
        return esp_rmaker_mqtt_publish(publish_topic, node_params_buf,
                                     strlen(node_params_buf), RMAKER_MQTT_QOS1, NULL);
    } else {
        ESP_LOGW(TAG, "MQTT not initialized. Cannot report Simple TS data.");
        return ESP_ERR_INVALID_STATE;
    }
}

static esp_err_t esp_rmaker_param_report_simple_time_series(const esp_rmaker_param_t *param)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (!(_param->prop_flags & PROP_FLAG_SIMPLE_TIME_SERIES)) {
        ESP_LOGE(TAG, "Parameter does not have SIMPLE_TIME_SERIES flag set.");
        return ESP_ERR_INVALID_ARG;
    }
    /* Use common implementation with no custom value, timestamp, or TTL */
    return esp_rmaker_simple_ts_data_report_internal(param, NULL, 0, 0, false);
}

esp_err_t esp_rmaker_param_notify(const esp_rmaker_param_t *param)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    ((_esp_rmaker_param_t *)param)->flags |= (RMAKER_PARAM_FLAG_VALUE_CHANGE | RMAKER_PARAM_FLAG_VALUE_NOTIFY);
    esp_err_t err = esp_rmaker_report_param_internal(RMAKER_PARAM_FLAG_VALUE_NOTIFY);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to report parameter");
    }
    return esp_rmaker_report_param_internal(RMAKER_PARAM_FLAG_VALUE_CHANGE);
}

esp_err_t esp_rmaker_param_update_and_report(const esp_rmaker_param_t *param, esp_rmaker_param_val_t val)
{
    esp_err_t err = esp_rmaker_param_update(param, val);
    /** Report parameter only if the RainMaker has started */
    if ((err == ESP_OK) && (esp_rmaker_get_state() == ESP_RMAKER_STATE_STARTED)) {
        if (((_esp_rmaker_param_t *)param)->prop_flags & PROP_FLAG_TIME_SERIES) {
            esp_rmaker_param_report_time_series(param);
        } else if (((_esp_rmaker_param_t *)param)->prop_flags & PROP_FLAG_SIMPLE_TIME_SERIES) {
            esp_rmaker_param_report_simple_time_series(param);
        }
        err = esp_rmaker_report_updated_params();
    }
    return err;
}

esp_err_t esp_rmaker_param_update_and_notify(const esp_rmaker_param_t *param, esp_rmaker_param_val_t val)
{
    esp_err_t err = esp_rmaker_param_update(param, val);
    /** Report parameter only if the RainMaker has started */
    if ((err == ESP_OK) && (esp_rmaker_get_state() == ESP_RMAKER_STATE_STARTED)) {
        if (((_esp_rmaker_param_t *)param)->prop_flags & PROP_FLAG_TIME_SERIES) {
            esp_rmaker_param_report_time_series(param);
        } else if (((_esp_rmaker_param_t *)param)->prop_flags & PROP_FLAG_SIMPLE_TIME_SERIES) {
            esp_rmaker_param_report_simple_time_series(param);
        }
        err = esp_rmaker_param_notify(param);
    }
    return err;
}

static esp_err_t esp_rmaker_report_all_ts_params(void)
{
    _esp_rmaker_device_t *device = esp_rmaker_node_get_first_device(esp_rmaker_get_node());
    while (device) {
        _esp_rmaker_param_t *param = device->params;
        while (param) {
            if (param->prop_flags & PROP_FLAG_TIME_SERIES) {
                esp_rmaker_param_report_time_series((esp_rmaker_param_t *)param);
            } else if (param->prop_flags & PROP_FLAG_SIMPLE_TIME_SERIES) {
                esp_rmaker_param_report_simple_time_series((esp_rmaker_param_t *)param);
            }
            param = param->next;
        }
        device = device->next;
    }
    return ESP_OK;
}


esp_err_t esp_rmaker_report_node_state(void)
{
    esp_err_t err = esp_rmaker_allocate_and_populate_params(0, false);
    if (err == ESP_OK) {
        /* Just checking if there are indeed any params to report by comparing with a decent enough
         * length as even the smallest possible data, Eg. '{"D":{"P":1}}' will be >= 13 bytes.
         */
        char *node_params_buf = esp_rmaker_param_get_buf(0);
        if (strlen(node_params_buf) >= RMAKER_MIN_VALID_PARAMS_SIZE) {
            esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic), NODE_PARAMS_LOCAL_INIT_TOPIC_SUFFIX, NODE_PARAMS_LOCAL_INIT_RULE);
            ESP_LOGI(TAG, "Reporting params (init): %s", node_params_buf);
            if (esp_rmaker_params_mqtt_init_done) {
                esp_rmaker_mqtt_publish(publish_topic, node_params_buf, strlen(node_params_buf), RMAKER_MQTT_QOS1, NULL);
            } else if (!esp_rmaker_is_local_only()) {
                ESP_LOGW(TAG, "Not reporting params since params mqtt not initialized yet.");
            }
        }
        /* Report all Time Series Params separately */
        return esp_rmaker_report_all_ts_params();
    }
    return err;
}

static esp_err_t esp_rmaker_restore_group_id(void)
{
    char *group_id = NULL;
    esp_err_t err = esp_rmaker_get_stored_group_id(&group_id);
    if (err == ESP_OK && group_id) {
        /* Subscribe to the stored group */
        err = esp_rmaker_register_for_group_params(group_id);
        free(group_id);
    }
    return err;
}

esp_err_t esp_rmaker_params_mqtt_init(void)
{
    /* First try to restore any saved group_id */
    esp_err_t err = esp_rmaker_restore_group_id();
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to restore group id from NVS");
    }

    /* Subscribe for parameter update requests */
    err = esp_rmaker_register_for_set_params();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Params MQTT Init done.");
        esp_rmaker_params_mqtt_init_done = true;
        /* Report the current node state i.e. values of all the node parameters */
        esp_rmaker_report_node_state();
    }
    return err;
}

char *esp_rmaker_param_get_name(const esp_rmaker_param_t *param)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return NULL;
    }
    return ((_esp_rmaker_param_t *)param)->name;
}

char *esp_rmaker_param_get_type(const esp_rmaker_param_t *param)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return NULL;
    }
    return ((_esp_rmaker_param_t *)param)->type;
}

esp_err_t esp_rmaker_raise_alert(const char *alert_str)
{
    char msg[ESP_RMAKER_MAX_ALERT_LEN + 1]; /* + 1 for NULL terminattion */
    strlcpy(msg, alert_str, sizeof(msg));
    char buf[ESP_RMAKER_MAX_ALERT_LEN + RMAKER_ALERT_STR_MARGIN];
    snprintf(buf, sizeof(buf), "{\"%s\":\"%s\"}", ESP_RMAKER_ALERT_KEY, msg);
    esp_rmaker_create_mqtt_topic(publish_topic, sizeof(publish_topic), NODE_PARAMS_ALERT_TOPIC_SUFFIX, NODE_PARAMS_ALERT_TOPIC_RULE);
    ESP_LOGI(TAG, "Reporting alert: %s", buf);
    return esp_rmaker_mqtt_publish(publish_topic, buf, strlen(buf), RMAKER_MQTT_QOS1, NULL);
}

esp_err_t esp_rmaker_param_report_simple_ts_data(const esp_rmaker_param_t *param, esp_rmaker_param_val_t val, int timestamp, uint16_t ttl_days)
{
    if (!param) {
        ESP_LOGE(TAG, "Param handle cannot be NULL.");
        return ESP_ERR_INVALID_ARG;
    }
    /* Verify that the parameter supports simple time series */
    _esp_rmaker_param_t *_param = (_esp_rmaker_param_t *)param;
    if (!(_param->prop_flags & PROP_FLAG_SIMPLE_TIME_SERIES)) {
        ESP_LOGE(TAG, "Parameter \"%s\" does not have PROP_FLAG_SIMPLE_TIME_SERIES flag.", _param->name);
        return ESP_ERR_INVALID_ARG;
    }
    /* Use common implementation with custom value, timestamp, and TTL */
    return esp_rmaker_simple_ts_data_report_internal(param, &val, timestamp, ttl_days, true);
}


/* Store group_id in NVS */
esp_err_t esp_rmaker_store_group_id(const char *group_id)
{
    nvs_handle handle;
    esp_err_t err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, RMAKER_GROUP_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    if (group_id && strlen(group_id) > 0) {
        err = nvs_set_str(handle, GROUP_ID_KEY, group_id);
    } else {
        err = nvs_erase_key(handle, GROUP_ID_KEY);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

/* Retrieve group_id from NVS */
esp_err_t esp_rmaker_get_stored_group_id(char **group_id)
{
    if (!group_id) {
        return ESP_ERR_INVALID_ARG;
    }
    *group_id = NULL;

    nvs_handle handle;
    esp_err_t err = nvs_open_from_partition(ESP_RMAKER_NVS_PART_NAME, RMAKER_GROUP_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }

    size_t required_size = 0;
    err = nvs_get_str(handle, GROUP_ID_KEY, NULL, &required_size);
    if (err != ESP_OK) {
        nvs_close(handle);
        return err;
    }

    char *id = calloc(1, required_size);
    if (!id) {
        nvs_close(handle);
        return ESP_ERR_NO_MEM;
    }
    err = nvs_get_str(handle, GROUP_ID_KEY, id, &required_size);
    nvs_close(handle);
    if (err == ESP_OK) {
        *group_id = id;
    } else {
        free(id);
    }
    return err;
}

esp_err_t esp_rmaker_publish_direct(const char *message)
{
    if (!active_group_id || !message) {
        ESP_LOGW(TAG, "Invalid arguments or active group not set");
        return ESP_ERR_INVALID_ARG;
    }

    char topic[128];
    snprintf(topic, sizeof(topic), "node/%s/direct/params/local/%s", esp_rmaker_get_node_id(), active_group_id);

    esp_err_t err = esp_rmaker_mqtt_publish(topic, (void *)message, strlen(message), 1, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to publish message to topic: %s", topic);
    } else {
        ESP_LOGI(TAG, "Message published to topic: %s", topic);
    }

    return err;
}

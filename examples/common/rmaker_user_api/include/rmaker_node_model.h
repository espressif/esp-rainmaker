/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Typed RainMaker node / device / param / scene model with JSON parsers.
 *
 * Layered on top of the raw JSON returned by rainmaker_cli_handler (and
 * the underlying app_rmaker_user_api). Useful for any consumer that wants
 * to walk a typed tree instead of re-parsing cJSON: controller UIs, REPL
 * pretty-printers, scene actors, MCP servers, etc.
 *
 * Memory: every parser populates heap-allocated structs whose nested
 * strings are owned by the struct. Free with rmaker_node_free /
 * rmaker_node_array_free.
 *
 * Requires CONFIG_ENABLE_RM_USER_HELPER_API.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>
#include <cJSON.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RMAKER_PARAM_BOOL,
    RMAKER_PARAM_INT,
    RMAKER_PARAM_FLOAT,
    RMAKER_PARAM_STRING,
    RMAKER_PARAM_OTHER,                 /* unknown / unsupported */
} rmaker_param_dtype_t;

typedef enum {
    RMAKER_UI_NONE = 0,
    RMAKER_UI_TOGGLE,
    RMAKER_UI_SLIDER,
    RMAKER_UI_HUE_SLIDER,
    RMAKER_UI_DROPDOWN,
    RMAKER_UI_TEXT,
    RMAKER_UI_TRIGGER,
} rmaker_param_ui_t;

typedef struct {
    char                 *name;         /* e.g. "Power" */
    char                 *type;         /* e.g. "esp.param.power" */
    rmaker_param_dtype_t  dtype;
    rmaker_param_ui_t     ui;
    bool                  writable;
    int32_t               i_min, i_max, i_step;  /* for INT, when bounds present */
    union {
        bool     b;
        int32_t  i;
        float    f;
        char    *s;                     /* owned */
    } value;
} rmaker_param_t;

typedef struct {
    char            *name;              /* config.devices[].name (stable API key) */
    char            *display_name;      /* esp.param.name runtime value, falling back to `name` */
    char            *type;              /* e.g. "esp.device.lightbulb" */
    char            *primary_param;     /* name of the param that maps to a tile toggle */
    rmaker_param_t  *params;
    size_t           params_count;
} rmaker_device_t;

typedef struct {
    char  *id;
    char  *name;
    /* Top-level device-name keys from the scene's action object —
     * the set of devices this scene touches on the host node. The full
     * action JSON is intentionally NOT cached: scenes are read-only
     * from the controller's perspective (edits live in the phone app)
     * and the JSON adds significant heap pressure on big accounts. */
    char  **target_devices;
    size_t  target_devices_count;
} rmaker_scene_t;

typedef struct {
    char            *id;                /* node_id */
    char            *name;              /* config.info.name */
    char            *type;              /* config.info.type */
    char            *fw_version;        /* config.info.fw_version */
    bool             online;
    bool             primary_role;      /* true if user role == primary */
    rmaker_device_t *devices;
    size_t           devices_count;
    rmaker_scene_t  *scenes;
    size_t           scenes_count;
    char            *scene_service;     /* service name to set_param against to execute a scene */
    char            *scene_param;       /* param name within that service */
    /* Local Control service from the node-list params (or a later MQTT
     * update). local_ctrl_known is false until a params object has been
     * examined. has_local_ctrl is false when that object has no
     * "Local Control" service, so callers skip the cloud params GET. */
    bool             local_ctrl_known;
    bool             has_local_ctrl;
    int              local_ctrl_type;   /* -1 if Type is absent; else 0/1/2 */
    char            *local_ctrl_pop;    /* owned; NULL when POP is absent */
} rmaker_node_t;

/**
 * @brief Parse a single node_details JSON object into a typed node struct.
 *
 * @param out         Caller-supplied node struct, populated on success.
 * @param node_details cJSON object as returned in the `node_details[]` array
 *                    by the /v1/user/nodes API (fields: id, status, config,
 *                    params, primary, ...).
 * @return true on success (out owned by caller — free with rmaker_node_free),
 *         false if the input is missing required fields.
 */
bool rmaker_node_parse(rmaker_node_t *out, const cJSON *node_details);

/**
 * @brief Parse a JSON array of node_details into a heap-allocated typed array.
 *
 * @param node_details_array cJSON array of node_details objects.
 * @param out                On success, pointer to a heap array (caller frees
 *                           with rmaker_node_array_free).
 * @param count              Number of entries in *out.
 * @return true on success, false on allocation failure.
 */
bool rmaker_node_array_parse(const cJSON *node_details_array,
                             rmaker_node_t **out, size_t *count);

/**
 * @brief Walk paginated /v1/user/nodes (with node_details/status/config/params)
 *        and parse all results into a typed node array.
 *
 * Uses the next_id cursor to fetch up to 20 pages. Caller must have already
 * initialised the User-API client (e.g. via rainmaker_cli_handler_init or
 * rmaker_user_api_auto_init_register). Free with rmaker_node_array_free.
 *
 * @param out   On success, heap array of nodes.
 * @param count Number of entries in *out.
 * @return ESP_OK on success, error code otherwise.
 */
esp_err_t rmaker_node_fetch_all(rmaker_node_t **out, size_t *count);

/**
 * @brief Walk paginated /v1/user/nodes?params=true&status=true and merge
 *        runtime values into an existing typed node array.
 *
 * Lightweight refresh path — useful for routine re-fetches where the
 * device structure hasn't changed but param values / connectivity may
 * have. Updates each cached node's `online` flag, every device's current
 * param values, and re-parses the scene list (only when the cache
 * already knows scene_service / scene_param — i.e. a full fetch happened
 * earlier).
 *
 * Devices and services configuration is NOT touched. Nodes present in
 * the response but absent from the cache are silently skipped — callers
 * pick up newly-added nodes by triggering rmaker_node_fetch_all().
 *
 * Caller is responsible for serialising access to the array.
 *
 * @param nodes Existing typed node array (mutated in place).
 * @param count Number of entries in nodes.
 * @return ESP_OK on success (even if some nodes from the response were
 *         skipped); ESP_FAIL on transport / parse failure.
 */
esp_err_t rmaker_node_apply_status_params(rmaker_node_t *nodes, size_t count);

/**
 * @brief Recompute a device's display_name from its esp.param.name
 *        value (or fall back to the static config name). Call after
 *        mutating any of the device's params from outside the parser
 *        (e.g. MQTT live updates) so the friendly name stays in sync
 *        with the runtime Name param.
 *
 *        Caller is responsible for serialising access to the device.
 */
void rmaker_device_refresh_display_name(rmaker_device_t *dev);

/**
 * @brief Record the Local Control service from a params object
 *        `{"POP":"...","Type":N}`. Pass NULL when the node-list params
 *        have been seen and the service is absent.
 *
 *        Caller serialises access to the node.
 */
void rmaker_node_set_local_ctrl(rmaker_node_t *node, const cJSON *service);

/** @brief Free a single node struct populated by rmaker_node_parse. */
void rmaker_node_free(rmaker_node_t *n);

/** @brief Free a node array populated by rmaker_node_array_parse / rmaker_node_fetch_all. */
void rmaker_node_array_free(rmaker_node_t *nodes, size_t count);

#ifdef __cplusplus
}
#endif

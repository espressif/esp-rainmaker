/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RainMaker controller data layer.
 *
 * Cache + worker + write-coalescing on top of the typed node model in
 * `rmaker_user_api`. Owned by a single background task; consumers read the
 * cache under rmaker_data_lock() / rmaker_data_unlock() and subscribe to a
 * change callback that fires when the cache is updated.
 *
 * UI-agnostic: the change callback is invoked from the worker task. UI-side
 * consumers (LVGL, terminal redraws, etc.) marshal it onto their own thread
 * (lv_async_call, post-to-event-loop, etc.) — this layer doesn't include any
 * UI headers.
 *
 * Requires the rmaker_user_api component with CONFIG_ENABLE_RM_USER_HELPER_API.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rmaker_node_model.h"
#include "rmaker_group_model.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RMAKER_DATA_STATE_INIT = 0,         /* pre-token, nothing fetched */
    RMAKER_DATA_STATE_NO_TOKEN,         /* online but auth token not yet received */
    RMAKER_DATA_STATE_FETCHING,
    RMAKER_DATA_STATE_READY,
    RMAKER_DATA_STATE_ERROR,
} rmaker_data_state_t;

/**
 * @brief View scope. Determines which endpoint the cache is populated
 *        from and what the UI sees as "all devices".
 *
 *        ALL_DEVICES — every node the signed-in user has access to.
 *                      Fetched via /v1/user/nodes (existing path).
 *        HOME        — only nodes assigned to the chosen Home.
 *                      Fetched via /v1/user/node_group?group_id=<H>.
 *                      The home's rooms (typed sub-groups) are also
 *                      cached so the UI can offer a per-room filter
 *                      without an extra round-trip.
 *        ROOM        — only nodes assigned to a single Room within a
 *                      Home. Smallest payload; no cross-room navigation.
 */
typedef enum {
    RMAKER_DATA_SCOPE_ALL_DEVICES = 0,
    RMAKER_DATA_SCOPE_HOME,
    RMAKER_DATA_SCOPE_ROOM,
} rmaker_data_scope_t;

/** @brief Subscriber callback. Runs on whichever task the marshaller dispatches
 *         to (worker task by default — see rmaker_data_set_marshaller). */
typedef void (*rmaker_data_change_cb_t)(void *user_data);

/** @brief Marshaller hook. Tier 1 calls this whenever a change notification
 *         needs delivery; the marshaller's job is to invoke `cb(user_data)`
 *         on whichever task the consumer wants. The default marshaller calls
 *         `cb(user_data)` synchronously on the worker task — safe for any
 *         non-UI subscriber but unsafe for callbacks that touch LVGL or other
 *         single-threaded UI state. UI consumers should register an LVGL
 *         (or equivalent) marshaller before subscribing. */
typedef void (*rmaker_data_marshal_fn)(rmaker_data_change_cb_t cb, void *user_data);

/**
 * @brief One-time init. Creates the worker task + mutex + pending queue,
 *        and registers rmaker_user_api_auto_init so the User-API client is
 *        ready as soon as a token arrives. Idempotent.
 */
void rmaker_data_init(void);

/**
 * @brief Post a *lightweight* refresh job to the worker — fetches
 *        /v1/user/nodes?params=true&status=true and merges current param
 *        values + connectivity flags into the existing cache without
 *        rebuilding device or service structure.
 *
 *        If the cache is empty (nothing fetched yet), the worker
 *        transparently falls through to a full fetch so the first call
 *        always populates the cache.
 *
 *        Safe from any task. Coalesced — multiple back-to-back requests
 *        collapse to one fetch. A pending full refresh takes priority
 *        and absorbs any lightweight refresh queued behind it.
 */
void rmaker_data_request_refresh(void);

/**
 * @brief Post a *full* refresh job to the worker — fetches the full
 *        node_details=true response and rebuilds the cache from scratch.
 *        Use this when you suspect device structure / scenes / services
 *        have changed (e.g. user pressed a Reload button after adding a
 *        node from the phone app).
 *
 *        Safe from any task. Coalesced. A queued lightweight refresh is
 *        cleared when a full refresh is requested.
 */
void rmaker_data_request_full_refresh(void);

/**
 * @brief Post a write job. value_json is the inner JSON for the param value
 *        (e.g. "true", "false", "42", "\"foo\""). Safe from any task. The
 *        cache is patched optimistically before the network round-trip;
 *        the cache reverts on failure via a forced refresh.
 *
 *        Repeated writes to the same (node, device, param) coalesce — only
 *        the most recent value lands in the next HTTP call.
 */
void rmaker_data_set_param(const char *node_id, const char *device_name,
                           const char *param_name, const char *value_json);

/**
 * Optional set-params transport. Default is rainmaker_cli_handler (cloud).
 * A controller with LAN-first local_ctrl should register
 * app_node_ctrl_set_node_params here.
 */
typedef esp_err_t (*rmaker_data_set_params_fn)(const char *node_id,
                                               const char *payload,
                                               char **response_data);
void rmaker_data_set_params_transport(rmaker_data_set_params_fn fn);

/**
 * @brief Maximum number of node entries the cloud accepts in a single
 *        PUT /v1/user/nodes/params array body. Callers fanning out to
 *        more than this must chunk and enqueue each batch separately
 *        via repeated rmaker_data_request_multi_set() calls.
 */
#define RMAKER_DATA_MULTI_SET_MAX_PER_REQUEST  25

/**
 * @brief Send one multi-node set_params payload — a single PUT
 *        /user/nodes/params request with an array body:
 *          [{"node_id":"<id>","payload":{"<dev>":{"<param>":<value>}}}, ...]
 *
 *        Use this when the same logical action needs to fan out to
 *        several nodes (e.g. a scene shared across nodes, or a "turn
 *        off everything in the Living Room" macro). The cloud applies
 *        each entry atomically per node within a single round-trip.
 *
 *        The cloud caps each request at
 *        RMAKER_DATA_MULTI_SET_MAX_PER_REQUEST entries — callers that
 *        need to address more nodes must split the array into batches
 *        of that size and enqueue each batch separately. The worker
 *        drains batches in FIFO order, so the cloud effectively sees
 *        N sequential PUTs for an N-batch fan-out.
 *
 *        Fire-and-forget — there's no optimistic cache patch (callers
 *        triggering scenes don't expect immediate state changes; for
 *        slider-style writes use rmaker_data_set_param). On transport
 *        failure a lightweight refresh is queued so the cache resyncs.
 *
 *        payload_json is duplicated; safe to free after the call.
 */
void rmaker_data_request_multi_set(const char *payload_json);

/**
 * @brief Register a change callback. Pass NULL to unregister. Single
 *        subscriber — repeated calls overwrite the previous callback.
 *        Dispatched via the registered marshaller (default: worker task,
 *        synchronous). UI subscribers should install a marshaller first.
 */
void rmaker_data_subscribe(rmaker_data_change_cb_t cb, void *user_data);

/* Wake the current subscriber. Used after an in-place cache edit so the
 * open screen repaints without waiting for the next cloud fetch. */
void rmaker_data_notify_changed(void);

/**
 * @brief Install a marshaller used to dispatch every change notification.
 *        Pass NULL to revert to the default (synchronous worker-task call).
 *        Must be set before subscribing if you need a non-default thread.
 */
void rmaker_data_set_marshaller(rmaker_data_marshal_fn fn);

/**
 * @brief Optional pre-fetch hook invoked by the worker before the first
 *        successful node fetch. Lets other modules piggy-back HTTPS calls
 *        onto rmaker_data's worker task — necessary because hosted/lwIP
 *        on Tab5 can hang if HTTPS calls alternate between FreeRTOS tasks.
 *
 *        Called once, on the worker task, after ensure_api_inited() but
 *        before rmaker_node_fetch_all(). Returns ESP_OK on success — the
 *        worker remembers the success and won't call the hook again.
 *        Failures are logged and ignored; the node fetch proceeds.
 *
 *        Single hook (last registration wins). Pass NULL to clear.
 */
typedef esp_err_t (*rmaker_data_pre_fetch_fn)(void);
void rmaker_data_register_pre_fetch(rmaker_data_pre_fetch_fn fn);

/** @brief Current cache state. Lock not required. */
rmaker_data_state_t rmaker_data_state(void);

/**
 * @brief Snapshot the current node array. Caller MUST hold rmaker_data_lock()
 *        before calling and release after reading. Pointers are stable until
 *        the next refresh completes.
 */
const rmaker_node_t *rmaker_data_nodes(size_t *count);

/**
 * @brief Get the current view scope. Loaded from NVS on init; defaults to
 *        ALL_DEVICES. Lock not required (read-only enum).
 */
rmaker_data_scope_t rmaker_data_get_scope(void);

/**
 * @brief Get the home_id selected by the active scope. Returns NULL when
 *        scope is ALL_DEVICES, otherwise a heap-stable pointer (caller
 *        must NOT free; valid until the next set_scope call). Caller
 *        should hold rmaker_data_lock during dereference.
 */
const char *rmaker_data_get_scope_home_id(void);

/**
 * @brief Get the room_id selected by the active scope. Returns NULL
 *        unless scope is ROOM. Same lifetime rules as
 *        rmaker_data_get_scope_home_id.
 */
const char *rmaker_data_get_scope_room_id(void);

/** @brief Friendly home name captured at set_scope time, for breadcrumb
 *         / status-bar display. NULL outside HOME / ROOM scope, or when
 *         no name was supplied (caller can fall back to id). */
const char *rmaker_data_get_scope_home_name(void);

/** @brief Friendly room name captured at set_scope time. NULL outside
 *         ROOM scope. */
const char *rmaker_data_get_scope_room_name(void);

/**
 * @brief Switch the active scope label. Persists to NVS. Does not fetch
 *        and does not drop the node cache — pages filter that cache
 *        locally. A network refresh happens at boot and from Reload.
 *
 *        Optional name parameters let the caller stash human-readable
 *        labels for status-bar / breadcrumb display. The data layer
 *        doesn't otherwise need them — pass NULL when only the IDs are
 *        known.
 *
 * @param scope     Mode to switch to.
 * @param home_id   Required when scope is HOME or ROOM. Ignored otherwise.
 * @param home_name Optional display name for the home.
 * @param room_id   Required when scope is ROOM. NULL otherwise.
 * @param room_name Optional display name for the room.
 */
void rmaker_data_set_scope(rmaker_data_scope_t scope,
                           const char *home_id, const char *home_name,
                           const char *room_id, const char *room_name);

/**
 * @brief Snapshot of the home metadata for the active scope (rooms with
 *        node_id lists). Returns NULL when scope is not HOME, or when
 *        the home fetch hasn't completed yet. Caller MUST hold
 *        rmaker_data_lock; pointer stable until the next refresh.
 */
const rmaker_home_t *rmaker_data_home(void);

/**
 * @brief One-shot fetch of the user's homes list (lightweight metadata
 *        only — used by the Settings home picker). Not cached; the
 *        Settings screen calls this when it opens and frees the result
 *        with rmaker_home_array_free.
 *
 *        Synchronous — call from rmaker_data's worker task only (e.g.
 *        from a callback fired by request_homes_list_fetch). Calling
 *        from a different task while the worker is mid-refresh has
 *        been observed to hang the hosted/lwIP stack on Tab5; routing
 *        through the worker keeps HTTPS single-threaded.
 */
esp_err_t rmaker_data_fetch_homes_list(rmaker_home_t **out, size_t *count);

/**
 * @brief Apply a direct-MQTT params/local payload into the cache.
 *        Intended for use from the esp_rmaker_controller MQTT callback
 *        (the "RMCTLService" subscription handler in
 *        components/esp_rainmaker/src/rainmaker_controller).
 *
 *        Payload shape mirrors what a node publishes to
 *          node/<node_id>/params/local[/<group_id>]
 *        i.e. a JSON object with device-name keys at the top level:
 *          {"Light":{"Power":true,"Brightness":75},
 *           "Connectivity":{"Connected":true}}
 *
 *        The Connectivity service is special-cased: a Connected bool
 *        flips the typed node's `online` flag. Other top-level keys
 *        are matched to a device on that node and their inner params
 *        are merged into the cache.
 *
 *        Nodes / devices / params not found in the current snapshot
 *        are silently skipped (e.g. the controller hasn't done a full
 *        node-details fetch yet, or the node is outside the active
 *        scope). Callers can ignore the return.
 *
 *        Safe to call from the rmaker MQTT task; takes the cache
 *        mutex briefly for the merge then notifies subscribers via
 *        the registered marshaller.
 *
 * @param node_id     Node id from the topic.
 * @param payload     Raw MQTT payload bytes (need not be NUL-terminated).
 * @param payload_len Length of payload in bytes.
 */
void rmaker_data_apply_mqtt_update(const char *node_id,
                                   const char *payload,
                                   size_t      payload_len);

/**
 * Schedule reports are not device params. The node publishes
 * {"Schedule":{"Schedules":[ ... ]}} (the value is a JSON array, or
 * sometimes a string holding that array). `fn` is called with the
 * array text after the cache mutex is released. NULL clears it.
 */
typedef void (*rmaker_data_schedules_fn_t)(const char *node_id,
                                           const char *schedules_json);
void rmaker_data_set_schedules_fn(rmaker_data_schedules_fn_t fn);

/**
 * @brief Async homes-list fetch via the worker task. Posts a one-shot
 *        job; the callback is invoked on the worker task with
 *        ownership of the heap homes array transferred to the caller
 *        (caller frees with rmaker_home_array_free).
 *
 *        UI consumers should marshal cb back to their UI thread (e.g.
 *        lv_async_call) before touching widgets.
 *
 * @param cb       Callback fired on success. NULL is permitted (fire
 *                 and forget — the result is leaked, useful for
 *                 warming any future cache).
 * @param user     Opaque user context passed verbatim to cb.
 */
typedef void (*rmaker_data_homes_cb_t)(rmaker_home_t *homes, size_t count,
                                       esp_err_t err, void *user);
void rmaker_data_request_homes_list_fetch(rmaker_data_homes_cb_t cb, void *user);

/**
 * @brief Async full node list via the worker (does not replace the
 *        scope cache). Callback owns the array and frees it with
 *        rmaker_node_array_free. Runs on the worker task.
 */
typedef void (*rmaker_data_nodes_cb_t)(rmaker_node_t *nodes, size_t count,
                                       esp_err_t err, void *user);
void rmaker_data_request_nodes_fetch(rmaker_data_nodes_cb_t cb, void *user);

/**
 * @brief Create a group or add/remove a node, on the worker task so
 *        HTTPS does not leave the hosted stack. `payload` is the JSON
 *        body the helper API expects. `group_id` is required for
 *        OPERATE and DELETE, and ignored for CREATE. `payload` is
 *        required for CREATE and OPERATE, and ignored for DELETE.
 *        The response pointer is only
 *        valid for the duration of `cb` (worker task, or the caller
 *        if a job is already in flight — then err is ESP_ERR_INVALID_STATE).
 */
typedef enum {
    RMAKER_GROUP_JOB_CREATE = 1,
    RMAKER_GROUP_JOB_OPERATE,
    RMAKER_GROUP_JOB_DELETE,
} rmaker_group_job_kind_t;

typedef void (*rmaker_data_group_cb_t)(esp_err_t err, const char *response, void *user);

void rmaker_data_request_group_job(rmaker_group_job_kind_t kind,
                                   const char *group_id,
                                   const char *payload,
                                   rmaker_data_group_cb_t cb,
                                   void *user);

void rmaker_data_lock(void);
void rmaker_data_unlock(void);

#ifdef __cplusplus
}
#endif

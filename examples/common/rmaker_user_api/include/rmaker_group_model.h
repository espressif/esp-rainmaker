/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Typed RainMaker group / home / room model.
 *
 * Wraps GET /v1/user/node_group with the params/sub_groups/node_list flags
 * to produce a flat array of "Homes". A Home is a top-level group whose
 * `type == "home"`; its rooms are the immediate sub-groups whose
 * `type == "room"`. Generic / untyped groups (e.g. user-created ad-hoc
 * groupings) are skipped — the controller's Home view targets the
 * structured Home/Room hierarchy.
 *
 * Each Home and each Room carries a flat list of node IDs (strings). The
 * controller cross-references those IDs against the typed node array
 * from rmaker_node_model when rendering tiles per room.
 *
 * Memory: every fetcher populates heap-allocated structs whose nested
 * strings are owned by the struct. Free with rmaker_home_array_free().
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include <esp_err.h>

#include "rmaker_node_model.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char    *id;            /* group_id */
    char    *name;          /* group_name */
    char   **node_ids;      /* array of strings — heap, each owned */
    size_t   node_ids_count;
} rmaker_room_t;

typedef struct {
    char         *id;
    char         *name;
    char        **node_ids;       /* All nodes assigned to the home (flat). */
    size_t        node_ids_count;
    rmaker_room_t *rooms;
    size_t        rooms_count;
    bool          is_home;        /* type == "home". Not a room chip. */
} rmaker_home_t;

/**
 * @brief Fetch all Homes for the signed-in user.
 *
 * Issues GET /v1/user/node_group?sub_groups=true&node_list=true&is_matter=true (with
 * pagination via next_id). Filters to top-level groups whose
 * `type == "home"` and includes only sub-groups whose `type == "room"`.
 *
 * Caller must have already initialised the User-API client. Free the
 * returned array with rmaker_home_array_free.
 *
 * @param out   On success, heap array of homes (may be empty).
 * @param count Number of entries in *out.
 * @return ESP_OK on success, error code otherwise.
 */
esp_err_t rmaker_home_fetch_all(rmaker_home_t **out, size_t *count);

/**
 * @brief Free a home array populated by rmaker_home_fetch_all.
 */
void rmaker_home_array_free(rmaker_home_t *homes, size_t count);

/**
 * @brief Fetch a single Home with full node_details for every node in
 *        it, plus its room hierarchy. Single round-trip call:
 *        GET /v1/user/node_group?group_id=<H>&node_details=true&sub_groups=true.
 *
 * Returns BOTH a populated rmaker_home_t (rooms carry node_id strings
 * only) and a typed rmaker_node_t array (full device / param trees).
 * The two are linked by node_id — each room's node_ids[] are a subset
 * of the home's node_ids[] and a subset of the returned nodes-by-id.
 *
 * Nodes that aren't assigned to this home are simply not returned. The
 * caller's existing per-node cache layer (rmaker_data) will replace any
 * older snapshot when this is the source of truth for Home view.
 *
 * Free with rmaker_home_array_free(home, 1) and
 * rmaker_node_array_free(nodes, count).
 *
 * @param home_id        Home group_id (must match a top-level
 *                       type=='home' group).
 * @param out_home       On success, *out_home points to a heap-allocated
 *                       single rmaker_home_t. Free with
 *                       rmaker_home_array_free(*out_home, 1).
 * @param out_nodes      On success, heap array of typed nodes for the
 *                       home. Free with rmaker_node_array_free.
 * @param out_node_count Number of entries in *out_nodes.
 * @return ESP_OK on success, error code otherwise.
 */
esp_err_t rmaker_home_fetch_with_nodes(const char     *home_id,
                                       rmaker_home_t **out_home,
                                       rmaker_node_t **out_nodes,
                                       size_t         *out_node_count);

/**
 * @brief Fetch full node_details for every node in a single Room.
 *        Single round-trip:
 *        GET /v1/user/node_group?group_id=<R>&node_details=true.
 *
 * No room metadata is returned (rooms have no sub-rooms; the caller
 * already has the room name/id from the parent home's room list). Use
 * this when the controller is locked to a single room — strictly fewer
 * bytes on the wire than fetching the whole home.
 *
 * Free with rmaker_node_array_free.
 *
 * @param room_id        Room group_id (a sub-group whose type=='room').
 * @param out_nodes      On success, heap array of typed nodes.
 * @param out_node_count Number of entries in *out_nodes.
 * @return ESP_OK on success, error code otherwise.
 */
esp_err_t rmaker_room_fetch_with_nodes(const char     *room_id,
                                       rmaker_node_t **out_nodes,
                                       size_t         *out_node_count);

#ifdef __cplusplus
}
#endif

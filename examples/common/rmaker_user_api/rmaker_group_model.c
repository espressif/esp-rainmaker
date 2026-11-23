/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Paginated fetch + parser for /v1/user/node_group, filtered down to the
 * Home / Room hierarchy that the controller's Home view consumes. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "rmaker_group_model.h"
#include "app_rmaker_user_api.h"

#include <cJSON.h>

static const char *TAG = "rmaker_group_model";

/* ---- Free helpers ------------------------------------------------------ */

static void free_node_ids(char **ids, size_t count)
{
    if (!ids) return;
    for (size_t i = 0; i < count; i++) free(ids[i]);
    free(ids);
}

static void free_room(rmaker_room_t *r)
{
    free(r->id);
    free(r->name);
    free_node_ids(r->node_ids, r->node_ids_count);
}

static void free_home(rmaker_home_t *h)
{
    free(h->id);
    free(h->name);
    free_node_ids(h->node_ids, h->node_ids_count);
    if (h->rooms) {
        for (size_t i = 0; i < h->rooms_count; i++) {
            free_room(&h->rooms[i]);
        }
    }
    free(h->rooms);
}

void rmaker_home_array_free(rmaker_home_t *homes, size_t count)
{
    if (!homes) return;
    for (size_t i = 0; i < count; i++) free_home(&homes[i]);
    free(homes);
}

/* ---- Parsing helpers --------------------------------------------------- */

static char *jdup(const cJSON *s)
{
    return (s && cJSON_IsString(s) && s->valuestring) ? strdup(s->valuestring) : NULL;
}

static const char *jstr(const cJSON *parent, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(parent, key));
}

/* Pull out a list of node IDs, accepting either of the two shapes the
 * group endpoint emits depending on the query flags:
 *   - "nodes": ["id1","id2",...]                  (node_list=true)
 *   - "node_details": [{"id":"id1",...},...]      (node_details=true)
 * Returns NULL with *out_count=0 when neither is present. */
static char **parse_node_ids(const cJSON *group, size_t *out_count)
{
    *out_count = 0;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(group, "nodes");
    bool from_details = false;
    if (!cJSON_IsArray(arr)) {
        arr = cJSON_GetObjectItemCaseSensitive(group, "node_details");
        from_details = true;
    }
    if (!cJSON_IsArray(arr)) return NULL;
    int n = cJSON_GetArraySize(arr);
    if (n <= 0) return NULL;

    char **ids = calloc((size_t)n, sizeof(char *));
    if (!ids) return NULL;
    size_t kept = 0;
    for (int i = 0; i < n; i++) {
        const cJSON *e = cJSON_GetArrayItem(arr, i);
        const char  *s = NULL;
        if (from_details) {
            /* node_details entry: pick the top-level "id" string. */
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(e, "id");
            if (cJSON_IsString(id) && id->valuestring) s = id->valuestring;
        } else if (cJSON_IsString(e) && e->valuestring) {
            s = e->valuestring;
        }
        if (s && s[0]) {
            ids[kept] = strdup(s);
            if (ids[kept]) kept++;
        }
    }
    if (kept == 0) { free(ids); return NULL; }
    *out_count = kept;
    return ids;
}

/* Append one subgroup object onto a home. Same group_id is not added
 * twice; a later copy can fill a name or node list the first lacked.
 * Type is not required: the phone app's room flag is not always present
 * on the list response, and a group created without type is still a
 * room the user expects to see. Matter fabrics are included; the list
 * query asks for them with is_matter=true. */
static void append_room(rmaker_home_t *home, const cJSON *g)
{
    const char *id = jstr(g, "group_id");
    if (!home || !id || !id[0]) return;
    for (size_t i = 0; i < home->rooms_count; i++) {
        rmaker_room_t *have = &home->rooms[i];
        if (!have->id || strcmp(have->id, id) != 0) continue;
        if (!have->name) have->name = jdup(cJSON_GetObjectItemCaseSensitive(g, "group_name"));
        if (!have->node_ids) have->node_ids = parse_node_ids(g, &have->node_ids_count);
        return;
    }
    rmaker_room_t *nr = realloc(home->rooms, (home->rooms_count + 1) * sizeof(*nr));
    if (!nr) return;
    home->rooms = nr;
    rmaker_room_t *r = &home->rooms[home->rooms_count];
    memset(r, 0, sizeof(*r));
    r->id = strdup(id);
    if (!r->id) return;
    r->name = jdup(cJSON_GetObjectItemCaseSensitive(g, "group_name"));
    r->node_ids = parse_node_ids(g, &r->node_ids_count);
    home->rooms_count++;
}

static rmaker_home_t *find_home(rmaker_home_t *homes, size_t count, const char *id)
{
    if (!id) return NULL;
    for (size_t i = 0; i < count; i++) {
        if (homes[i].id && strcmp(homes[i].id, id) == 0) return &homes[i];
    }
    return NULL;
}

static bool room_known(rmaker_home_t *homes, size_t count, const char *id)
{
    if (!id) return false;
    for (size_t h = 0; h < count; h++) {
        if (homes[h].id && strcmp(homes[h].id, id) == 0 && homes[h].rooms_count == 0) return true;
        for (size_t r = 0; r < homes[h].rooms_count; r++) {
            if (homes[h].rooms[r].id && strcmp(homes[h].rooms[r].id, id) == 0) return true;
        }
    }
    return false;
}

/* Object entries in sub_groups become rooms. String entries are only
 * ids; the caller resolves those against the top-level group list. */
static void parse_rooms(const cJSON *home_obj, rmaker_home_t *home)
{
    const cJSON *subs = cJSON_GetObjectItemCaseSensitive(home_obj, "sub_groups");
    if (!cJSON_IsArray(subs)) return;
    int n = cJSON_GetArraySize(subs);
    for (int i = 0; i < n; i++) {
        const cJSON *sg = cJSON_GetArrayItem(subs, i);
        if (!cJSON_IsObject(sg)) continue;
        append_room(home, sg);
    }
}

/* ---- Pagination + parse one-shot --------------------------------------- */

/* Walk paginated /v1/user/node_group?... with a dedicated query string,
 * accumulating the `groups` array entries from each page into `all`.
 * Same retry shape as rmaker_node_model.fetch_pages — two attempts per
 * page with a short gap, single error log per failure class. */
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
            .api_name         = "user/node_group",
            .api_version      = "v1",
            .api_query_params = query,
            .api_payload      = NULL,
        };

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
            if (attempt + 1 < 2) vTaskDelay(pdMS_TO_TICKS(500));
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

        cJSON *groups = cJSON_GetObjectItem(root, "groups");
        if (cJSON_IsArray(groups)) {
            cJSON *item;
            while ((item = cJSON_DetachItemFromArray(groups, 0)) != NULL) {
                cJSON_AddItemToArray(all, item);
            }
        }

        cJSON *nid = cJSON_GetObjectItem(root, "next_id");
        if (cJSON_IsString(nid) && nid->valuestring && nid->valuestring[0]) {
            next_id = strdup(nid->valuestring);
        }
        cJSON_Delete(root);

        pages++;
        if (pages > 10) {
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

esp_err_t rmaker_home_fetch_all(rmaker_home_t **out, size_t *count)
{
    if (!out || !count) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    *count = 0;

    /* Single round-trip handles both: top-level groups + their immediate
     * sub-groups + per-group node ID lists. The response wraps each
     * sub-group's nodes inline when the home itself was requested with
     * node_list=true&sub_groups=true&is_matter=true. */
    cJSON *groups = fetch_pages("sub_groups=true&node_list=true&is_matter=true", "home_fetch");
    if (!groups) return ESP_FAIL;

    int n = cJSON_GetArraySize(groups);
    if (n <= 0) { cJSON_Delete(groups); return ESP_OK; }

    /* Allocate worst-case and shrink as needed. */
    rmaker_home_t *homes = calloc((size_t)n, sizeof(rmaker_home_t));
    if (!homes) { cJSON_Delete(groups); return ESP_ERR_NO_MEM; }

    size_t kept = 0;
    for (int i = 0; i < n; i++) {
        const cJSON *g    = cJSON_GetArrayItem(groups, i);
        const char  *type = jstr(g, "type");
        if (!type || strcmp(type, "home") != 0) continue;

        rmaker_home_t *h = &homes[kept];
        h->id   = jdup(cJSON_GetObjectItemCaseSensitive(g, "group_id"));
        if (!h->id) continue;
        h->name = jdup(cJSON_GetObjectItemCaseSensitive(g, "group_name"));
        h->is_home = true;
        h->node_ids = parse_node_ids(g, &h->node_ids_count);
        parse_rooms(g, h);
        kept++;
    }

    /* sub_groups sometimes lists child ids as strings instead of
     * objects. The full record is a sibling in `groups`. */
    for (int i = 0; i < n; i++) {
        const cJSON *g = cJSON_GetArrayItem(groups, i);
        const char *type = jstr(g, "type");
        if (!type || strcmp(type, "home") != 0) continue;
        rmaker_home_t *h = find_home(homes, kept, jstr(g, "group_id"));
        const cJSON *subs = cJSON_GetObjectItemCaseSensitive(g, "sub_groups");
        if (!h || !cJSON_IsArray(subs)) continue;
        int sn = cJSON_GetArraySize(subs);
        for (int s = 0; s < sn; s++) {
            const cJSON *sg = cJSON_GetArrayItem(subs, s);
            if (!cJSON_IsString(sg) || !sg->valuestring) continue;
            for (int j = 0; j < n; j++) {
                const cJSON *og = cJSON_GetArrayItem(groups, j);
                const char *oid = jstr(og, "group_id");
                if (oid && strcmp(oid, sg->valuestring) == 0) {
                    append_room(h, og);
                    break;
                }
            }
        }
    }

    /* A room created on its own (no parent, or parent not in this page)
     * is not nested. Keep it as a home with no children so the UI can
     * still offer it next to All. Skip anything already stored as a room. */
    for (int i = 0; i < n && kept < (size_t)n; i++) {
        const cJSON *g = cJSON_GetArrayItem(groups, i);
        if (!cJSON_IsObject(g)) continue;
        const char *type = jstr(g, "type");
        if (type && strcmp(type, "home") == 0) continue;
        const char *id = jstr(g, "group_id");
        if (!id || room_known(homes, kept, id)) continue;
        const char *parent = jstr(g, "parent_group_id");
        rmaker_home_t *ph = find_home(homes, kept, parent);
        if (ph) {
            append_room(ph, g);
            continue;
        }
        rmaker_home_t *h = &homes[kept];
        memset(h, 0, sizeof(*h));
        h->id   = strdup(id);
        if (!h->id) continue;
        h->name = jdup(cJSON_GetObjectItemCaseSensitive(g, "group_name"));
        h->node_ids = parse_node_ids(g, &h->node_ids_count);
        kept++;
    }

    for (size_t h = 0; h < kept; h++) {
        ESP_LOGD(TAG, "home '%s' nodes=%u rooms=%u",
                 homes[h].name ? homes[h].name : "?",
                 (unsigned)homes[h].node_ids_count,
                 (unsigned)homes[h].rooms_count);
        for (size_t r = 0; r < homes[h].rooms_count; r++) {
            ESP_LOGD(TAG, "  room '%s' nodes=%u",
                     homes[h].rooms[r].name ? homes[h].rooms[r].name : "?",
                     (unsigned)homes[h].rooms[r].node_ids_count);
        }
    }

    cJSON_Delete(groups);

    if (kept == 0) {
        free(homes);
        return ESP_OK;
    }
    *out   = homes;
    *count = kept;
    ESP_LOGD(TAG, "fetched %u home(s)", (unsigned)kept);
    return ESP_OK;
}

/* Same paginated walk as fetch_pages above, except scoped to a single
 * group_id. Captures the first page's groups[0] metadata (rooms +
 * id/name) once, then accumulates node_details across all pages into a
 * detached array suitable for rmaker_node_array_parse. The metadata is
 * cJSON_Duplicate'd from the first page so we can free the per-page
 * roots without losing it. */
static esp_err_t fetch_single_group(const char *group_id,
                                    bool        include_subgroups,
                                    cJSON     **out_first_group,
                                    cJSON     **out_node_details_array)
{
    *out_first_group        = NULL;
    *out_node_details_array = cJSON_CreateArray();
    if (!*out_node_details_array) return ESP_ERR_NO_MEM;

    char base_query[192];
    snprintf(base_query, sizeof(base_query),
             "group_id=%s&node_details=true%s",
             group_id, include_subgroups ? "&sub_groups=true" : "");
    const char *what = include_subgroups ? "home_with_nodes" : "room_with_nodes";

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
            .api_name         = "user/node_group",
            .api_version      = "v1",
            .api_query_params = query,
            .api_payload      = NULL,
        };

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
            if (attempt + 1 < 2) vTaskDelay(pdMS_TO_TICKS(500));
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

        cJSON *groups = cJSON_GetObjectItem(root, "groups");
        if (cJSON_IsArray(groups) && cJSON_GetArraySize(groups) > 0) {
            cJSON *g = cJSON_GetArrayItem(groups, 0);
            if (!*out_first_group) {
                /* Duplicate without the bulky node_details — we
                 * accumulate those separately and the metadata copy
                 * shouldn't shadow / duplicate them. */
                cJSON *nd = cJSON_DetachItemFromObjectCaseSensitive(g, "node_details");
                *out_first_group = cJSON_Duplicate(g, 1);
                if (nd) {
                    /* Drain straight into the accumulator before
                     * disposing — we already detached. */
                    cJSON *item;
                    while ((item = cJSON_DetachItemFromArray(nd, 0)) != NULL) {
                        cJSON_AddItemToArray(*out_node_details_array, item);
                    }
                    cJSON_Delete(nd);
                }
            } else {
                cJSON *nd = cJSON_GetObjectItem(g, "node_details");
                if (cJSON_IsArray(nd)) {
                    cJSON *item;
                    while ((item = cJSON_DetachItemFromArray(nd, 0)) != NULL) {
                        cJSON_AddItemToArray(*out_node_details_array, item);
                    }
                }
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
    ESP_LOGD(TAG, "%s: %d page(s), %d node(s)",
             what, pages, cJSON_GetArraySize(*out_node_details_array));
    return ESP_OK;

fail:
    free(next_id);
    cJSON_Delete(*out_node_details_array);
    cJSON_Delete(*out_first_group);
    *out_node_details_array = NULL;
    *out_first_group        = NULL;
    return ESP_FAIL;
}

esp_err_t rmaker_home_fetch_with_nodes(const char     *home_id,
                                       rmaker_home_t **out_home,
                                       rmaker_node_t **out_nodes,
                                       size_t         *out_node_count)
{
    if (!home_id || !out_home || !out_nodes || !out_node_count) return ESP_ERR_INVALID_ARG;
    *out_home       = NULL;
    *out_nodes      = NULL;
    *out_node_count = 0;

    cJSON *first      = NULL;
    cJSON *node_array = NULL;
    esp_err_t err = fetch_single_group(home_id, true, &first, &node_array);
    if (err != ESP_OK) return err;

    /* Build the typed home struct from the first-page metadata. */
    rmaker_home_t *home = calloc(1, sizeof(*home));
    if (!home) {
        cJSON_Delete(first);
        cJSON_Delete(node_array);
        return ESP_ERR_NO_MEM;
    }
    if (first) {
        home->id   = jdup(cJSON_GetObjectItemCaseSensitive(first, "group_id"));
        home->name = jdup(cJSON_GetObjectItemCaseSensitive(first, "group_name"));
        const char *type = jstr(first, "type");
        home->is_home = type && strcmp(type, "home") == 0;
        /* The home's own node_ids — present when the API also returns a
         * top-level "nodes" array. With node_details=true the API
         * returns node_details (which we already drained), so fall
         * back to extracting IDs from the parsed node array later if
         * needed. For now, leave node_ids empty — UI uses the typed
         * node array directly. */
        parse_rooms(first, home);
    }
    cJSON_Delete(first);

    /* Parse the typed node array. */
    rmaker_node_t *nodes = NULL;
    size_t         count = 0;
    bool ok = rmaker_node_array_parse(node_array, &nodes, &count);
    cJSON_Delete(node_array);
    if (!ok) {
        free_home(home);
        free(home);
        return ESP_ERR_NO_MEM;
    }

    *out_home       = home;
    *out_nodes      = nodes;
    *out_node_count = count;
    ESP_LOGD(TAG, "home '%s': %u node(s), %u room(s)",
             home->name ? home->name : "?",
             (unsigned)count, (unsigned)home->rooms_count);
    return ESP_OK;
}

esp_err_t rmaker_room_fetch_with_nodes(const char     *room_id,
                                       rmaker_node_t **out_nodes,
                                       size_t         *out_node_count)
{
    if (!room_id || !out_nodes || !out_node_count) return ESP_ERR_INVALID_ARG;
    *out_nodes      = NULL;
    *out_node_count = 0;

    cJSON *first      = NULL;
    cJSON *node_array = NULL;
    esp_err_t err = fetch_single_group(room_id, false, &first, &node_array);
    if (err != ESP_OK) return err;
    cJSON_Delete(first);   /* Room metadata is the caller's responsibility. */

    rmaker_node_t *nodes = NULL;
    size_t         count = 0;
    bool ok = rmaker_node_array_parse(node_array, &nodes, &count);
    cJSON_Delete(node_array);
    if (!ok) return ESP_ERR_NO_MEM;

    *out_nodes      = nodes;
    *out_node_count = count;
    ESP_LOGD(TAG, "room: %u node(s)", (unsigned)count);
    return ESP_OK;
}

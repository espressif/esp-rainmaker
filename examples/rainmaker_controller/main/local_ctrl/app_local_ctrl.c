/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * LAN path for rainmaker_controller: mDNS _esp_local_ctrl._tcp + HTTP
 * esp_local_controller. Failures are returned to the CLI handler so it can
 * fall back to the cloud User API.
 */

#include "sdkconfig.h"

#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <cJSON.h>
#include <esp_check.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <mdns.h>

#include "app_provision.h"
#include "app_rmaker_user_helper_api.h"
#include "esp_local_controller.h"
#include "rmaker_data.h"
#include "esp_rmaker_core.h"
#include "protocomm_ext.h"
#include "protocomm_ext_security.h"

static const char *TAG = "app_local_ctrl";

#define MDNS_SVC                 "_esp_local_ctrl"
#define MDNS_PROTO               "_tcp"
#define PROP_NAME_CONFIG         "config"
#define PROP_NAME_PARAMS         "params"
#define SEC2_USERNAME            "wifiprov"
#define DEFAULT_HTTP_PORT        8080
/* RainMaker registers config at 0 and params at 1. Confirm by name before use. */
#define KNOWN_IDX_CONFIG         0
#define KNOWN_IDX_PARAMS         1
/* Drop an idle HTTP session so this controller does not hold the peer's only socket. */
#define SESSION_IDLE_S           180

typedef struct {
    char node_id[64];
    char pop[64];
    char url[80];
    int sec_type;     /* 0 / 1 / 2; -1 unknown */
    int params_idx;   /* -1 unknown */
    int config_idx;   /* -1 unknown */
    uint32_t last_used;
    int64_t mdns_miss_until_us; /* 0 = no miss cooldown */
    int64_t no_local_until_us;  /* 0 = not a negative "no Local Control" cache */
    int64_t handshake_retry_us; /* 0 = handshake may run now */
    bool force_proto;           /* next handshake must include proto-ver */
    bool idle_parked;           /* closed for idle; periodic warm must not reopen */
    uint8_t sec_fail_streak;    /* consecutive security failures; 0 = none */
} cred_cache_t;

typedef struct {
    bool active;
    char node_id[64];
    char url[80];
    char pop[64];
    int sec_type;
    int params_idx;
    int config_idx;
    int64_t last_used_us;
    /* Held for this device's HTTP only. Other devices do not wait on it. */
    SemaphoreHandle_t mu;
    esp_http_client_config_t http_cfg;
    protocomm_ext_security1_params_t sec1;
    protocomm_ext_security2_params_t sec2;
    protocomm_ext_t *pc;
    esp_local_controller_t *ctrl;
} local_session_t;

/* Hot cache of URL, mDNS miss and handshake backoff. POP and Type for every
 * node live on rmaker_node_t, filled from the node list, so dropping a slot
 * does not forget a password while that cache is ready. Eight entries are
 * enough for the nodes this controller has talked to recently. */
static cred_cache_t s_creds[8];
static uint32_t s_cred_clock;
/*
 * Several live HTTP sessions, one per device. The table lock covers the
 * session reservations, active flags, and credential cache. Each slot lock
 * covers that device's HTTP client and idle timestamp. A LAN
 * write does not take the cloud User-API lock. One protocomm instance is
 * not thread-safe, and two tasks must not fill the same slot.
 */
#define LOCAL_SESSION_SLOTS CONFIG_EXAMPLE_RM_LOCAL_CTRL_MAX_SESSIONS
static local_session_t s_sessions[LOCAL_SESSION_SLOTS];
static StaticSemaphore_t s_table_mu_buf;
static StaticSemaphore_t s_slot_mu_buf[LOCAL_SESSION_SLOTS];
static SemaphoreHandle_t s_table_mu;
static portMUX_TYPE s_table_init_mux = portMUX_INITIALIZER_UNLOCKED;
static void (*s_api_lock_fn)(void);
static void (*s_api_unlock_fn)(void);

void app_local_ctrl_set_api_guard(void (*lock)(void), void (*unlock)(void))
{
    s_api_lock_fn = lock;
    s_api_unlock_fn = unlock;
}

static void session_locks_init(void)
{
    portENTER_CRITICAL(&s_table_init_mux);
    if (!s_table_mu) {
        for (size_t i = 0; i < LOCAL_SESSION_SLOTS; i++) {
            s_sessions[i].mu = xSemaphoreCreateMutexStatic(&s_slot_mu_buf[i]);
        }
        s_table_mu = xSemaphoreCreateRecursiveMutexStatic(&s_table_mu_buf);
    }
    portEXIT_CRITICAL(&s_table_init_mux);
}

static void table_lock(void)
{
    session_locks_init();
    xSemaphoreTakeRecursive(s_table_mu, portMAX_DELAY);
}

static void table_unlock(void)
{
    xSemaphoreGiveRecursive(s_table_mu);
}

/* Caller must not hold the table lock. One device's HTTP does not block another. */
static void slot_lock(local_session_t *s)
{
    xSemaphoreTake(s->mu, portMAX_DELAY);
}

static void slot_unlock(local_session_t *s)
{
    xSemaphoreGive(s->mu);
}

/* Caller owns the slot lock. */
static bool session_is_idle(const local_session_t *s)
{
    return s->active && esp_timer_get_time() - s->last_used_us > SESSION_IDLE_S * 1000000LL;
}

static void session_close_transport(local_session_t *s)
{
    if (s->ctrl) {
        esp_local_controller_stop_session(s->ctrl);
        esp_local_controller_delete(s->ctrl);
        s->ctrl = NULL;
    }
    if (s->pc) {
        protocomm_ext_delete(s->pc);
        s->pc = NULL;
    }
    s->pop[0] = '\0';
}

/* Keep the reservation until the transport is closed. */
static void session_teardown(local_session_t *s)
{
    session_close_transport(s);
    table_lock();
    s->active = false;
    s->node_id[0] = '\0';
    table_unlock();
}

static local_session_t *session_find(const char *node_id)
{
    if (!node_id) {
        return NULL;
    }
    for (size_t i = 0; i < LOCAL_SESSION_SLOTS; i++) {
        if (s_sessions[i].node_id[0] && strcmp(s_sessions[i].node_id, node_id) == 0) {
            return &s_sessions[i];
        }
    }
    return NULL;
}

/* Caller owns the table lock. Publish the reservation with its slot locked. */
static local_session_t *session_reserve(const char *node_id)
{
    for (size_t i = 0; i < LOCAL_SESSION_SLOTS; i++) {
        local_session_t *s = &s_sessions[i];
        if (!s->node_id[0] && xSemaphoreTake(s->mu, 0) == pdTRUE) {
            snprintf(s->node_id, sizeof(s->node_id), "%s", node_id);
            return s;
        }
    }
    return NULL;
}

static void cred_force_proto(const char *node_id);
static void cred_mark_idle_parked(const char *node_id);

/* Reclaim one idle slot after the caller has released the table lock.
 * Keeping the slot lock while closing the transport prevents another
 * command from reserving the slot before its HTTP resources are gone. */
static bool session_reclaim_one_idle(void)
{
    session_locks_init();
    for (size_t i = 0; i < LOCAL_SESSION_SLOTS; i++) {
        local_session_t *s = &s_sessions[i];
        if (xSemaphoreTake(s->mu, 0) != pdTRUE) {
            continue;
        }
        if (!session_is_idle(s)) {
            slot_unlock(s);
            continue;
        }

        char node_id[sizeof(s->node_id)];
        snprintf(node_id, sizeof(node_id), "%s", s->node_id);
        ESP_LOGI(TAG, "reclaiming idle local session %s", node_id);
        cred_force_proto(node_id);
        cred_mark_idle_parked(node_id);
        session_teardown(s);
        slot_unlock(s);
        return true;
    }
    return false;
}

/* Cache entries are valid only while the caller holds the table lock. */
static void cred_touch(cred_cache_t *slot)
{
    if (!slot) {
        return;
    }
    slot->last_used = ++s_cred_clock;
}

static cred_cache_t *cred_find(const char *node_id)
{
    for (size_t i = 0; i < sizeof(s_creds) / sizeof(s_creds[0]); i++) {
        if (s_creds[i].node_id[0] && strcmp(s_creds[i].node_id, node_id) == 0) {
            cred_touch(&s_creds[i]);
            return &s_creds[i];
        }
    }
    return NULL;
}

static bool cred_has_local(const cred_cache_t *slot)
{
    return slot && (slot->pop[0] || slot->sec_type == 0);
}

static void cred_slot_init(cred_cache_t *slot, const char *node_id)
{
    memset(slot, 0, sizeof(*slot));
    slot->params_idx = -1;
    slot->config_idx = -1;
    slot->sec_type = -1;
    strncpy(slot->node_id, node_id, sizeof(slot->node_id) - 1);
    cred_touch(slot);
}

static cred_cache_t *cred_slot(const char *node_id)
{
    cred_cache_t *slot = cred_find(node_id);
    if (slot) {
        return slot;
    }
    for (size_t i = 0; i < sizeof(s_creds) / sizeof(s_creds[0]); i++) {
        if (!s_creds[i].node_id[0]) {
            slot = &s_creds[i];
            break;
        }
    }
    if (!slot) {
        cred_cache_t *placeholder = NULL;
        slot = &s_creds[0];
        for (size_t i = 0; i < sizeof(s_creds) / sizeof(s_creds[0]); i++) {
            if (!cred_has_local(&s_creds[i]) &&
                    (!placeholder || s_creds[i].last_used < placeholder->last_used)) {
                placeholder = &s_creds[i];
            }
            if (s_creds[i].last_used < slot->last_used) {
                slot = &s_creds[i];
            }
        }
        if (placeholder) {
            slot = placeholder;
        }
        ESP_LOGW(TAG, "cred cache full, evicting %s", slot->node_id);
    }
    cred_slot_init(slot, node_id);
    return slot;
}

/* Existing or empty slot only. A miss / negative cache must not evict a POP. */
static cred_cache_t *cred_slot_optional(const char *node_id)
{
    cred_cache_t *slot = cred_find(node_id);
    if (slot) {
        return slot;
    }
    for (size_t i = 0; i < sizeof(s_creds) / sizeof(s_creds[0]); i++) {
        if (!s_creds[i].node_id[0]) {
            cred_slot_init(&s_creds[i], node_id);
            return &s_creds[i];
        }
    }
    return NULL;
}

static void cred_store_pop_sec(const char *node_id, const char *pop, int sec_type)
{
    table_lock();
    cred_cache_t *slot = cred_slot(node_id);
    if (pop) {
        strncpy(slot->pop, pop, sizeof(slot->pop) - 1);
        slot->pop[sizeof(slot->pop) - 1] = '\0';
    }
    if (sec_type >= 0) {
        slot->sec_type = sec_type;
    }
    slot->no_local_until_us = 0;
    table_unlock();
}

static void cred_store_url(const char *node_id, const char *url)
{
    table_lock();
    cred_cache_t *slot = cred_slot(node_id);
    if (url) {
        strncpy(slot->url, url, sizeof(slot->url) - 1);
        slot->url[sizeof(slot->url) - 1] = '\0';
    }
    slot->force_proto = false;
    slot->handshake_retry_us = 0;
    slot->sec_fail_streak = 0;
    table_unlock();
}

/* Security handshake failed. Keep the URL, drop the cached POP so the next
 * attempt re-reads Local Control.POP, and run a full proto-ver handshake
 * after a backoff. The cloud POP often does not change; refusing it forever
 * leaves the node on the cloud path. */
static void cred_defer_handshake(const char *node_id)
{
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    if (!slot) {
        table_unlock();
        return;
    }
    if (slot->sec_fail_streak < 255) {
        slot->sec_fail_streak++;
    }
    unsigned step = slot->sec_fail_streak;
    if (step > 3) {
        step = 3;
    }
    int backoff_s = 20 * (int)step;
    slot->pop[0] = '\0';
    slot->sec_type = -1;
    slot->force_proto = true;
    slot->handshake_retry_us = esp_timer_get_time() + ((int64_t)backoff_s * 1000000LL);
    if (slot->sec_fail_streak == 1) {
        ESP_LOGW(TAG, "%s local security failed; full handshake retries in %d s",
                 node_id, backoff_s);
    }
    table_unlock();
}

static void cred_force_proto(const char *node_id)
{
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    if (slot) {
        slot->force_proto = true;
    }
    table_unlock();
}

static void cred_mark_idle_parked(const char *node_id)
{
    table_lock();
    cred_cache_t *slot = cred_slot(node_id);
    if (slot) {
        slot->idle_parked = true;
    }
    table_unlock();
}

static void cred_clear_idle_parked(const char *node_id)
{
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    if (slot) {
        slot->idle_parked = false;
    }
    table_unlock();
}

static bool handshake_is_deferred(const char *node_id)
{
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    bool deferred = slot && slot->handshake_retry_us != 0 &&
                    esp_timer_get_time() < slot->handshake_retry_us;
    table_unlock();
    return deferred;
}

static void cred_store_idx(const char *node_id, const char *prop_name, int idx)
{
    table_lock();
    cred_cache_t *slot = cred_slot(node_id);
    if (strcmp(prop_name, PROP_NAME_PARAMS) == 0) {
        slot->params_idx = idx;
    } else if (strcmp(prop_name, PROP_NAME_CONFIG) == 0) {
        slot->config_idx = idx;
    }
    table_unlock();
}

static void cred_invalidate_idx(const char *node_id)
{
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    if (slot) {
        slot->params_idx = -1;
        slot->config_idx = -1;
    }
    table_unlock();
}

static bool mdns_miss_is_cooling(const char *node_id)
{
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_MISS_TTL_S == 0
    (void)node_id;
    return false;
#else
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    bool cooling = slot && esp_timer_get_time() < slot->mdns_miss_until_us;
    table_unlock();
    return cooling;
#endif
}

static void mdns_miss_mark(const char *node_id)
{
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_MISS_TTL_S == 0
    (void)node_id;
#else
    table_lock();
    cred_cache_t *slot = cred_slot_optional(node_id);
    if (!slot) {
        ESP_LOGD(TAG, "mDNS miss for %s not cached; cred table holds real POPs", node_id);
        table_unlock();
        return;
    }
    bool first = (slot->mdns_miss_until_us == 0);
    slot->mdns_miss_until_us = esp_timer_get_time() +
                               ((int64_t)CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_MISS_TTL_S * 1000000LL);
    if (first) {
        ESP_LOGW(TAG, "mDNS miss for %s, skip lookup for %d s",
                 node_id, CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_MISS_TTL_S);
    }
    table_unlock();
#endif
}

static void cred_note_no_local(const char *node_id)
{
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_NO_CREDS_TTL_S == 0
    (void)node_id;
#else
    table_lock();
    cred_cache_t *slot = cred_slot_optional(node_id);
    if (!slot || cred_has_local(slot)) {
        table_unlock();
        return;
    }
    slot->no_local_until_us = esp_timer_get_time() +
                              ((int64_t)CONFIG_EXAMPLE_RM_LOCAL_CTRL_NO_CREDS_TTL_S * 1000000LL);
    ESP_LOGD(TAG, "no Local Control creds for %s, skip cloud params for %d s",
             node_id, CONFIG_EXAMPLE_RM_LOCAL_CTRL_NO_CREDS_TTL_S);
    table_unlock();
#endif
}

static void mdns_miss_clear(const char *node_id)
{
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    if (slot) {
        slot->mdns_miss_until_us = 0;
    }
    table_unlock();
}

/* Read Local Control.POP / Type from one params object.
 * This POP is not the BLE/SoftAP provisioning PoP. */
static bool read_local_ctrl_service(cJSON *obj, char *pop, size_t pop_len, int *sec_type)
{
    if (!cJSON_IsObject(obj)) {
        return false;
    }
    cJSON *lc = cJSON_GetObjectItem(obj, "Local Control");
    if (!cJSON_IsObject(lc)) {
        return false;
    }
    pop[0] = '\0';
    *sec_type = -1;
    cJSON *pop_j = cJSON_GetObjectItem(lc, "POP");
    if (cJSON_IsString(pop_j) && pop_j->valuestring && pop_j->valuestring[0]) {
        strncpy(pop, pop_j->valuestring, pop_len - 1);
        pop[pop_len - 1] = '\0';
    }
    cJSON *type_j = cJSON_GetObjectItem(lc, "Type");
    if (cJSON_IsNumber(type_j)) {
        *sec_type = type_j->valueint;
    }
    return pop[0] != '\0' || *sec_type == 0;
}

/*
 * Cloud node *config* only has the Local Control schema. The password is the
 * current value in node *params*. GET /user/nodes/params is either the
 * service map itself or one object keyed by node id:
 *   {"Local Control":{"POP":"...","Type":2}, ...}
 *   {"<node_id>":{"Local Control":{"POP":"...","Type":2}}}
 * Never substitute the provisioning PoP.
 */
static bool parse_local_ctrl_from_params_json(const char *json, const char *node_id,
                                              char *pop, size_t pop_len, int *sec_type)
{
    if (!json || !pop || !sec_type || pop_len == 0) {
        return false;
    }
    *sec_type = -1;
    pop[0] = '\0';

    cJSON *root = cJSON_Parse(json);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }

    bool ok = read_local_ctrl_service(root, pop, pop_len, sec_type);
    if (!ok) {
        cJSON *params = cJSON_GetObjectItem(root, "params");
        ok = read_local_ctrl_service(params, pop, pop_len, sec_type);
    }
    if (!ok && node_id && node_id[0]) {
        ok = read_local_ctrl_service(cJSON_GetObjectItem(root, node_id), pop, pop_len, sec_type);
    }
    if (!ok) {
        for (cJSON *child = root->child; child && !ok; child = child->next) {
            ok = read_local_ctrl_service(child, pop, pop_len, sec_type);
        }
    }
    cJSON_Delete(root);
    return ok;
}

/* POP and Type from the node-list cache. absent is set when that cache
 * has already seen this node's params and there is no usable Local
 * Control service, so the caller must not hit the cloud. */
static bool cred_from_node_cache(const char *node_id, char *pop, size_t pop_len,
                                 int *sec_type, bool *absent)
{
    *absent = false;
    if (rmaker_data_state() != RMAKER_DATA_STATE_READY) {
        return false;
    }
    bool got = false;
    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count; i++) {
        const rmaker_node_t *n = &nodes[i];
        if (!n->id || strcmp(n->id, node_id) != 0) {
            continue;
        }
        if (n->has_local_ctrl &&
                (n->local_ctrl_type == 0 || (n->local_ctrl_pop && n->local_ctrl_pop[0]))) {
            snprintf(pop, pop_len, "%s", n->local_ctrl_pop ? n->local_ctrl_pop : "");
            *sec_type = n->local_ctrl_type;
            got = true;
        } else if (n->local_ctrl_known) {
            *absent = true;
        }
        break;
    }
    rmaker_data_unlock();
    return got;
}

static esp_err_t cred_ensure(const char *node_id, char *pop, size_t pop_len, int *sec_type)
{
    bool absent = false;
    char cached_pop[64] = {0};
    int cached_type = -1;
    bool from_node_cache = cred_from_node_cache(node_id, cached_pop, sizeof(cached_pop), &cached_type, &absent);
    table_lock();
    cred_cache_t *cached = cred_find(node_id);
    if (from_node_cache) {
        bool pop_differs = cached && cached->pop[0] && strcmp(cached->pop, cached_pop) != 0;
        bool changed = !cred_has_local(cached) || !cached || cached->sec_type != cached_type ||
                       strcmp(cached->pop, cached_pop) != 0;
        if (changed) {
            cred_store_pop_sec(node_id, cached_pop, cached_type);
            if (pop_differs) {
                cred_force_proto(node_id);
            }
            ESP_LOGI(TAG, "%s Local Control credentials from node cache (type=%d, pop_len=%u)",
                     node_id, cached_type, (unsigned)strlen(cached_pop));
        }
        snprintf(pop, pop_len, "%s", cached_pop);
        *sec_type = cached_type;
        table_unlock();
        return ESP_OK;
    }
    if (absent) {
        if (cached) {
            cached->pop[0] = '\0';
            cached->sec_type = -1;
            cached->no_local_until_us = 0;
        }
        table_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    /* CLI builds have no node cache. Reuse a POP this process already read. */
    if (cred_has_local(cached)) {
        snprintf(pop, pop_len, "%s", cached->pop);
        *sec_type = cached->sec_type;
        table_unlock();
        return ESP_OK;
    }
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_NO_CREDS_TTL_S
    if (cached && cached->no_local_until_us &&
            esp_timer_get_time() < cached->no_local_until_us) {
        table_unlock();
        return ESP_ERR_NOT_FOUND;
    }
#endif
    table_unlock();

    /* Params (not config) carry current POP / Type values.
     * Only this cloud read takes the User-API guard. mDNS and the LAN
     * handshake stay off that lock so another device's set can proceed. */
    char *params = NULL;
    if (s_api_lock_fn) {
        s_api_lock_fn();
    }
    esp_err_t got = app_rmaker_user_helper_api_get_node_params(node_id, &params);
    if (s_api_unlock_fn) {
        s_api_unlock_fn();
    }
    if (got != ESP_OK || !params) {
        free(params);
        return ESP_ERR_NOT_FOUND;
    }
    bool ok = parse_local_ctrl_from_params_json(params, node_id, pop, pop_len, sec_type);
    free(params);
    if (!ok) {
        cred_note_no_local(node_id);
        return ESP_ERR_NOT_FOUND;
    }
    cred_store_pop_sec(node_id, pop, *sec_type);
    ESP_LOGI(TAG, "%s Local Control credentials from cloud params (type=%d, pop_len=%u)",
             node_id, *sec_type, (unsigned)strlen(pop));
    return ESP_OK;
}

static bool ipv4_from_result(const mdns_result_t *r, char *ip, size_t ip_len)
{
    if (!r || !ip || ip_len < 8) {
        return false;
    }
    for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
        if (a->addr.type == ESP_IPADDR_TYPE_V4) {
            snprintf(ip, ip_len, IPSTR, IP2STR(&a->addr.u_addr.ip4));
            return true;
        }
    }
    return false;
}

static bool node_is_self(const char *node_id)
{
    const char *self = esp_rmaker_get_node_id();
    return self && node_id && strcmp(self, node_id) == 0;
}

/* One PTR browse answers every node. A direct SRV query uses the instance
 * name, which older firmware leaves as "Local Control Service".
 * Cap is 16 hits: enough for a small home; larger installs rely on the
 * SRV-by-node-id path. The published table is the last successful browse.
 * It is not cleared while a query is in flight and it does not expire, so a
 * tap during the refresh still sees the previous hits. The UI warm task
 * refreshes it about once a minute, or on the next pass after an SRV miss.
 * A CLI build has no warm task and runs the browse inline on an SRV miss.
 * The scratch buffer is static: 16 * 144 B does not fit the 8 KB warm stack. */
#define MDNS_BROWSE_MAX       16
#define MDNS_BROWSE_PERIOD_US (60 * 1000000LL)
#define MDNS_BROWSE_FOLLOWUPS 2

typedef struct {
    char node_id[64];
    char url[80];
} mdns_hit_t;

static mdns_hit_t s_browse_hits[MDNS_BROWSE_MAX];
static size_t s_browse_n;
static bool s_browse_ready;
static bool s_browse_running;
static int64_t s_browse_next_us;
static bool s_browse_srv_miss;
static StaticSemaphore_t s_browse_mu_buf;
static SemaphoreHandle_t s_browse_mu;
static portMUX_TYPE s_browse_init_mux = portMUX_INITIALIZER_UNLOCKED;

static void browse_mu_init(void)
{
    if (s_browse_mu) {
        return;
    }
    portENTER_CRITICAL(&s_browse_init_mux);
    if (!s_browse_mu) {
        s_browse_mu = xSemaphoreCreateMutexStatic(&s_browse_mu_buf);
    }
    portEXIT_CRITICAL(&s_browse_init_mux);
}

static void browse_lock(void)
{
    browse_mu_init();
    if (s_browse_mu) {
        xSemaphoreTake(s_browse_mu, portMAX_DELAY);
    }
}

static void browse_unlock(void)
{
    if (s_browse_mu) {
        xSemaphoreGive(s_browse_mu);
    }
}

static bool url_from_mdns_result(const mdns_result_t *r, char *url, size_t url_len,
                                 uint32_t address_timeout_ms)
{
    char ip[16];
    if (!ipv4_from_result(r, ip, sizeof(ip))) {
#if CONFIG_LWIP_IPV4
        if (!address_timeout_ms || !r->hostname || !r->hostname[0]) {
            return false;
        }
        /* A service reply may omit the target host's address records. */
        esp_ip4_addr_t addr;
        esp_err_t err = mdns_query_a(r->hostname, address_timeout_ms, &addr);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "mDNS host lookup %s: %s", r->hostname, esp_err_to_name(err));
            return false;
        }
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&addr));
        ESP_LOGI(TAG, "mDNS resolved %s via A record to %s", r->hostname, ip);
#else
        (void)address_timeout_ms;
        return false;
#endif
    }
    uint16_t port = r->port ? r->port : DEFAULT_HTTP_PORT;
    snprintf(url, url_len, "http://%s:%u", ip, (unsigned)port);
    return true;
}

static const char *result_node_id(const mdns_result_t *r)
{
    if (r->txt) {
        for (size_t i = 0; i < r->txt_count; i++) {
            if (r->txt[i].key && r->txt[i].value && r->txt[i].value[0] &&
                    strcmp(r->txt[i].key, "node_id") == 0) {
                return r->txt[i].value;
            }
        }
    }
    if (r->instance_name && r->instance_name[0]) {
        return r->instance_name;
    }
    return NULL;
}

static void hit_remember(mdns_hit_t *hits, size_t *n, size_t cap,
                         const char *node_id, const char *url)
{
    if (!node_id || !node_id[0] || !url || !url[0] || !hits || !n) {
        return;
    }
    for (size_t i = 0; i < *n; i++) {
        if (strcmp(hits[i].node_id, node_id) == 0) {
            snprintf(hits[i].url, sizeof(hits[i].url), "%s", url);
            return;
        }
    }
    if (*n >= cap) {
        return;
    }
    strncpy(hits[*n].node_id, node_id, sizeof(hits[*n].node_id) - 1);
    hits[*n].node_id[sizeof(hits[*n].node_id) - 1] = '\0';
    snprintf(hits[*n].url, sizeof(hits[*n].url), "%s", url);
    (*n)++;
}

static bool browse_cached(const char *node_id, char *url, size_t url_len)
{
    bool found = false;
    browse_lock();
    for (size_t i = 0; i < s_browse_n; i++) {
        if (strcmp(s_browse_hits[i].node_id, node_id) == 0 && s_browse_hits[i].url[0]) {
            snprintf(url, url_len, "%s", s_browse_hits[i].url);
            found = true;
            break;
        }
    }
    browse_unlock();
    return found;
}

/* false: the query failed and the published table must stay as it was.
 * true: n is a complete result, including zero when the LAN has no peers. */
static bool mdns_browse_collect(mdns_hit_t *hits, size_t cap, size_t *out_n)
{
    *out_n = 0;
    uint32_t timeout = CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_TIMEOUT_MS;
    if (timeout < 1200) {
        timeout = 1200;
    }
    mdns_result_t *results = NULL;
    esp_err_t err = mdns_query_ptr(MDNS_SVC, MDNS_PROTO, timeout, MDNS_BROWSE_MAX, &results);
    if (err != ESP_OK) {
        if (results) {
            mdns_query_results_free(results);
        }
        return false;
    }
    if (!results) {
        return true;
    }

    int followups = 0;
    for (mdns_result_t *r = results; r && *out_n < cap; r = r->next) {
        const char *id = result_node_id(r);
        if (!id) {
            continue;
        }
        char url[80];
        if (!url_from_mdns_result(r, url, sizeof(url), 0)) {
            if (followups >= MDNS_BROWSE_FOLLOWUPS) {
                continue;
            }
            followups++;
            bool ok;
            if (r->hostname && r->hostname[0] && r->port) {
                ok = url_from_mdns_result(r, url, sizeof(url), timeout);
            } else {
                const char *inst = (r->instance_name && r->instance_name[0]) ? r->instance_name : id;
                mdns_result_t *srv = NULL;
                ok = mdns_query_srv(inst, MDNS_SVC, MDNS_PROTO, timeout, &srv) == ESP_OK &&
                     srv && url_from_mdns_result(srv, url, sizeof(url), timeout);
                if (srv) {
                    mdns_query_results_free(srv);
                }
            }
            if (!ok) {
                continue;
            }
        }
        hit_remember(hits, out_n, cap, id, url);
    }
    mdns_query_results_free(results);
    return true;
}

static bool mdns_stack_ready(void)
{
    /* AUTO_ENABLE=n means this node never called mdns_init(). Second init is OK. */
    esp_err_t err = mdns_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "mdns_init: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

/* Swap the published table only after a successful query. A failed query
 * leaves the previous hits in place. force ignores the one-minute cadence
 * (CLI, where the user is already waiting on this command). */
static void mdns_browse_fill(bool force)
{
    if (!mdns_stack_ready()) {
        return;
    }
    int64_t now = esp_timer_get_time();
    browse_lock();
    if (s_browse_running || (!force && !s_browse_srv_miss && now < s_browse_next_us)) {
        browse_unlock();
        return;
    }
    s_browse_running = true;
    s_browse_srv_miss = false;
    browse_unlock();

    static mdns_hit_t scratch[MDNS_BROWSE_MAX];
    size_t n = 0;
    bool collected = mdns_browse_collect(scratch, MDNS_BROWSE_MAX, &n);
    browse_lock();
    s_browse_running = false;
    if (!collected) {
        s_browse_srv_miss = true;
        browse_unlock();
        return;
    }
    if (n > 0) {
        memcpy(s_browse_hits, scratch, n * sizeof(scratch[0]));
    }
    s_browse_n = n;
    s_browse_ready = true;
    s_browse_next_us = esp_timer_get_time() + MDNS_BROWSE_PERIOD_US;
    browse_unlock();
}

static esp_err_t mdns_find_node(const char *node_id, char *url, size_t url_len)
{
    if (node_is_self(node_id)) {
        return ESP_ERR_NOT_FOUND;
    }

    if (!mdns_stack_ready()) {
        return ESP_FAIL;
    }
    esp_err_t err;

    if (browse_cached(node_id, url, url_len)) {
        return ESP_OK;
    }

    /* RainMaker sets the _esp_local_ctrl instance name to the node id. */
    mdns_result_t *results = NULL;
    err = mdns_query_srv(node_id, MDNS_SVC, MDNS_PROTO,
                         CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_TIMEOUT_MS, &results);
    bool found = false;
    if (err == ESP_OK && results) {
        for (mdns_result_t *r = results; r; r = r->next) {
            if (url_from_mdns_result(r, url, url_len,
                                     CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_TIMEOUT_MS)) {
                found = true;
                break;
            }
        }
        if (!found) {
            ESP_LOGW(TAG, "mDNS service %s has no resolved IPv4 address", node_id);
        }
    } else {
        ESP_LOGI(TAG, "mDNS SRV lookup %s: %s", node_id,
                 err == ESP_OK ? "no result" : esp_err_to_name(err));
    }
    if (results) {
        mdns_query_results_free(results);
    }
    if (found) {
        return ESP_OK;
    }

#if CONFIG_EXAMPLE_RM_UI_ENABLE
    /* Do not block the set on a PTR walk. Ask the warm task to refresh, and
     * do not start the miss cooldown until one browse has completed. */
    browse_lock();
    s_browse_srv_miss = true;
    bool ready = s_browse_ready;
    browse_unlock();
    if (!ready) {
        return ESP_ERR_NOT_FINISHED;
    }
    return ESP_ERR_NOT_FOUND;
#else
    mdns_browse_fill(true);
    return browse_cached(node_id, url, url_len) ? ESP_OK : ESP_ERR_NOT_FOUND;
#endif
}

static esp_err_t apply_security(local_session_t *s, int peer_sec_ver)
{
    /* Cloud Type is authoritative when known. A lower peer sec_ver is a spoof. */
    int sec = -1;
    if (s->sec_type >= 0) {
        if (peer_sec_ver >= 0 && peer_sec_ver < s->sec_type) {
            ESP_LOGW(TAG, "%s: peer sec_ver=%d is below cloud Type=%d; refusing downgrade",
                     s->node_id, peer_sec_ver, s->sec_type);
            return ESP_ERR_INVALID_STATE;
        }
        sec = (peer_sec_ver > s->sec_type) ? peer_sec_ver : s->sec_type;
    } else if (peer_sec_ver >= 0) {
        sec = peer_sec_ver;
    }
    if (sec < 0) {
        return ESP_ERR_INVALID_STATE;
    }

    protocomm_ext_security_method_t method = PROTOCOMM_EXT_SECURITY_METHOD_NONE;
    const void *sec_data = NULL;
    if (sec == 1) {
        if (!s->pop[0]) {
            ESP_LOGE(TAG, "Sec1 needs POP but cloud params have empty Local Control.POP");
            return ESP_ERR_INVALID_ARG;
        }
        method = PROTOCOMM_EXT_SECURITY_METHOD_SECURITY_1;
        s->sec1.data = (const uint8_t *)s->pop;
        s->sec1.len = (uint16_t)strlen(s->pop);
        sec_data = &s->sec1;
    } else if (sec == 2) {
        /* Username is fixed. The password is only Local Control.POP from
         * cloud node params, not the provisioning PoP. */
        if (!s->pop[0]) {
            ESP_LOGE(TAG, "Sec2 needs POP (password) but cloud params have empty Local Control.POP");
            return ESP_ERR_INVALID_ARG;
        }
        method = PROTOCOMM_EXT_SECURITY_METHOD_SECURITY_2;
        s->sec2.username = SEC2_USERNAME;
        s->sec2.username_len = (uint16_t)strlen(SEC2_USERNAME);
        s->sec2.password = s->pop;
        s->sec2.password_len = (uint16_t)strlen(s->pop);
        sec_data = &s->sec2;
    } else if (sec != 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return protocomm_ext_set_security(s->pc, method, sec_data);
}

static void session_load_identity(local_session_t *s, const char *url, const char *pop, int sec_type)
{
    strncpy(s->url, url, sizeof(s->url) - 1);
    s->url[sizeof(s->url) - 1] = '\0';
    if (pop) {
        strncpy(s->pop, pop, sizeof(s->pop) - 1);
        s->pop[sizeof(s->pop) - 1] = '\0';
    }
    s->sec_type = sec_type;
    s->params_idx = -1;
    s->config_idx = -1;
    table_lock();
    cred_cache_t *c = cred_find(s->node_id);
    if (c) {
        s->params_idx = c->params_idx;
        s->config_idx = c->config_idx;
    }
    table_unlock();
}

static esp_err_t session_create_ctrl(local_session_t *s)
{
    memset(&s->http_cfg, 0, sizeof(s->http_cfg));
    s->http_cfg.url = s->url;
    s->http_cfg.timeout_ms = CONFIG_EXAMPLE_RM_LOCAL_CTRL_HTTP_TIMEOUT_MS;
    /* TCP keepalive so an idle peer socket is detected before the next
     * setparams blocks on a dead connection for the whole HTTP timeout. */
    s->http_cfg.keep_alive_enable = true;
    s->http_cfg.keep_alive_idle = 5;
    s->http_cfg.keep_alive_interval = 5;
    s->http_cfg.keep_alive_count = 3;

    protocomm_ext_config_data_t pe_cfg = {
        .transport_method = PROTOCOMM_EXT_TRANSPORT_METHOD_HTTP,
        .security_method = PROTOCOMM_EXT_SECURITY_METHOD_NONE,
        .transport_data = &s->http_cfg,
        .security_data = NULL,
    };
    s->pc = protocomm_ext_new(&pe_cfg);
    if (!s->pc) {
        return ESP_FAIL;
    }
    s->ctrl = esp_local_controller_create(s->pc);
    if (!s->ctrl) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t session_handshake(local_session_t *s, bool skip_version, bool *security_failed)
{
    esp_err_t err;
    if (security_failed) {
        *security_failed = false;
    }
    if (skip_version && s->sec_type >= 0) {
        err = apply_security(s, s->sec_type);
        if (err != ESP_OK) {
            return err;
        }
        err = protocomm_ext_open_session(s->pc, NULL);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s open_session: %s", s->node_id, esp_err_to_name(err));
            return err;
        }
        err = esp_local_controller_establish_security(s->ctrl);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s establish_security: %s", s->node_id, esp_err_to_name(err));
            cred_defer_handshake(s->node_id);
            if (security_failed) {
                *security_failed = true;
            }
            return err;
        }
    } else {
        /* proto-ver, command0 and command1 stay on this HTTP client.
         * fetch_version opens the connection and does not close it. */
        err = esp_local_controller_fetch_version(s->ctrl, NULL);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s fetch_version: %s", s->node_id, esp_err_to_name(err));
            return err;
        }
        esp_local_controller_version_t ver = {0};
        err = esp_local_controller_get_version(s->ctrl, &ver);
        if (err != ESP_OK) {
            return err;
        }
        err = apply_security(s, ver.sec_ver);
        if (err != ESP_OK) {
            esp_local_controller_version_free(&ver);
            return err;
        }
        err = esp_local_controller_establish_security(s->ctrl);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s establish_security: %s", s->node_id, esp_err_to_name(err));
            esp_local_controller_version_free(&ver);
            cred_defer_handshake(s->node_id);
            if (security_failed) {
                *security_failed = true;
            }
            return err;
        }
        s->sec_type = ver.sec_ver;
        cred_store_pop_sec(s->node_id, s->pop, ver.sec_ver);
        esp_local_controller_version_free(&ver);
    }
    cred_store_url(s->node_id, s->url);
    s->last_used_us = esp_timer_get_time();
    table_lock();
    s->active = true;
    table_unlock();
    ESP_LOGI(TAG, "local session %s @ %s (sec=%d%s)", s->node_id, s->url,
             s->sec_type, skip_version ? ", cached sec" : ", proto-ver");
    return ESP_OK;
}

static esp_err_t session_connect(local_session_t *s, const char *url,
                                 const char *pop, int sec_type, bool skip_version,
                                 bool *security_failed)
{
    session_load_identity(s, url, pop, sec_type);
    /* One line per new session, so the MAX_SESSIONS ceiling can be judged
     * from internal heap before and after the HTTP client and handshake. */
    uint32_t heap_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t largest_before = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    esp_err_t err = session_create_ctrl(s);
    if (err != ESP_OK) {
        return err;
    }
    err = session_handshake(s, skip_version, security_failed);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "session open heap internal %u -> %u, largest %u -> %u (sec=%d)",
             (unsigned)heap_before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)largest_before,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             s->sec_type);
    return ESP_OK;
}

static esp_err_t session_ensure(const char *node_id, local_session_t **out)
{
    *out = NULL;
    /* This controller is already the node. Skip mDNS and do not cache a miss. */
    if (node_is_self(node_id)) {
        return ESP_ERR_NOT_FOUND;
    }
    /* A user action or the device page clears the idle park so this node
     * can be opened again. The periodic warm task checks the flag first
     * and does not call in here. */
    cred_clear_idle_parked(node_id);
    /* BLE is up, or it just stopped. Leave live sessions alone and do not
     * start a handshake or an mDNS query that would cache a false miss. */
    if (app_provision_holds_wifi()) {
        return ESP_ERR_NOT_FOUND;
    }
    local_session_t *s;
    for (;;) {
        table_lock();
        s = session_find(node_id);
        if (!s) {
            s = session_reserve(node_id);
            table_unlock();
            if (!s) {
                if (session_reclaim_one_idle()) {
                    continue;
                }
                ESP_LOGI(TAG, "Local session limit (%d) reached for %s", LOCAL_SESSION_SLOTS, node_id);
                return ESP_ERR_NOT_FOUND;
            }
            break;
        }
        table_unlock();
        slot_lock(s);
        if (strcmp(s->node_id, node_id) != 0) {
            slot_unlock(s);
            continue;
        }
        if (app_provision_holds_wifi()) {
            slot_unlock(s);
            return ESP_ERR_NOT_FOUND;
        }
        if (s->active && !session_is_idle(s)) {
            s->last_used_us = esp_timer_get_time();
            *out = s;
            return ESP_OK;
        }
        ESP_LOGI(TAG, "closing idle local session %s", node_id);
        cred_force_proto(node_id);
        table_lock();
        s->active = false;
        table_unlock();
        session_close_transport(s);
        break;
    }

    esp_err_t err = ESP_ERR_NOT_FOUND;
    char pop[64] = {0};
    int sec_type = -1;
    if (app_provision_holds_wifi() || handshake_is_deferred(node_id)) {
        goto fail;
    }
    if (cred_ensure(node_id, pop, sizeof(pop), &sec_type) != ESP_OK ||
        (sec_type != 0 && !pop[0])) {
        ESP_LOGD(TAG, "no Local Control POP/Type for %s", node_id);
        goto fail;
    }
    if (app_provision_holds_wifi()) {
        goto fail;
    }
    table_lock();
    cred_cache_t *cached = cred_find(node_id);
    bool skip_ver = sec_type >= 0 && cached && !cached->force_proto;
    char cached_url[80] = {0};
    if (cached && cached->url[0]) {
        memcpy(cached_url, cached->url, sizeof(cached_url));
    }
    table_unlock();

    bool sec_fail = false;
    if (cached_url[0]) {
        err = session_connect(s, cached_url, pop, sec_type, skip_ver, &sec_fail);
        if (err == ESP_OK) {
            *out = s;
            return ESP_OK;
        }
        if (sec_fail || mdns_miss_is_cooling(node_id)) {
            goto fail;
        }
        session_close_transport(s);
        ESP_LOGW(TAG, "%s cached URL failed, mDNS rediscover", node_id);
    } else if (mdns_miss_is_cooling(node_id)) {
        goto fail;
    }

    char url[80];
    err = mdns_find_node(node_id, url, sizeof(url));
    if (err != ESP_OK) {
        if (err == ESP_ERR_NOT_FINISHED) {
            ESP_LOGD(TAG, "mDNS browse not ready for %s", node_id);
        } else {
            ESP_LOGW(TAG, "no local session %s (%s)", node_id, esp_err_to_name(err));
            mdns_miss_mark(node_id);
        }
        goto fail;
    }
    mdns_miss_clear(node_id);

    err = session_connect(s, url, pop, sec_type, false, &sec_fail);
    if (err == ESP_OK) {
        *out = s;
        return ESP_OK;
    }

fail:
    session_teardown(s);
    slot_unlock(s);
    return err;
}

static void session_put(local_session_t *s)
{
    slot_unlock(s);
}

void app_local_ctrl_browse_refresh(void)
{
    mdns_browse_fill(false);
}

esp_err_t app_local_ctrl_prepare(const char *node_id)
{
    if (!node_id) {
        return ESP_ERR_INVALID_ARG;
    }
    local_session_t *s = NULL;
    esp_err_t err = session_ensure(node_id, &s);
    if (s) {
        session_put(s);
    }
    return err;
}

void app_local_ctrl_close_idle(void)
{
    session_locks_init();
    for (size_t i = 0; i < LOCAL_SESSION_SLOTS; i++) {
        local_session_t *s = &s_sessions[i];
        if (xSemaphoreTake(s->mu, 0) != pdTRUE) {
            continue;
        }
        if (session_is_idle(s)) {
            ESP_LOGI(TAG, "closing idle local session %s", s->node_id);
            cred_force_proto(s->node_id);
            cred_mark_idle_parked(s->node_id);
            session_teardown(s);
        }
        slot_unlock(s);
    }
}

bool app_local_ctrl_idle_parked(const char *node_id)
{
    if (!node_id) {
        return false;
    }
    table_lock();
    cred_cache_t *slot = cred_find(node_id);
    bool parked = slot && slot->idle_parked;
    table_unlock();
    return parked;
}

bool app_local_ctrl_has_session(const char *node_id)
{
    table_lock();
    local_session_t *live = session_find(node_id);
    bool ok = live && live->active;
    table_unlock();
    return ok;
}

int app_local_ctrl_session_count(void)
{
    table_lock();
    int n = 0;
    for (size_t i = 0; i < LOCAL_SESSION_SLOTS; i++) {
        if (s_sessions[i].active) {
            n++;
        }
    }
    table_unlock();
    return n;
}

static esp_err_t prop_name_is(esp_local_controller_t *ctrl, uint32_t index, const char *name)
{
    esp_local_controller_prop_t *props = NULL;
    size_t n = 0;
    esp_err_t err = esp_local_controller_get_property_values(ctrl, &index, 1, &props, &n);
    if (err != ESP_OK || n == 0 || !props) {
        if (props) {
            esp_local_controller_props_free(props, n);
        }
        return err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
    }
    bool match = props[0].name && strcmp(props[0].name, name) == 0;
    esp_local_controller_props_free(props, n);
    return match ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static esp_err_t find_prop_index(esp_local_controller_t *ctrl, const char *name, uint32_t *index)
{
    uint32_t count = 0;
    ESP_RETURN_ON_ERROR(esp_local_controller_get_property_count(ctrl, &count), TAG, "count");
    if (count == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    uint32_t indices[ESP_LOCAL_CONTROLLER_MAX_PROPERTIES];
    if (count > ESP_LOCAL_CONTROLLER_MAX_PROPERTIES) {
        count = ESP_LOCAL_CONTROLLER_MAX_PROPERTIES;
    }
    for (uint32_t i = 0; i < count; i++) {
        indices[i] = i;
    }
    esp_local_controller_prop_t *props = NULL;
    size_t n = 0;
    ESP_RETURN_ON_ERROR(esp_local_controller_get_property_values(ctrl, indices, count, &props, &n),
                        TAG, "get props");
    esp_err_t found = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < n; i++) {
        if (props[i].name && strcmp(props[i].name, name) == 0) {
            *index = (uint32_t)i;
            found = ESP_OK;
            break;
        }
    }
    esp_local_controller_props_free(props, n);
    return found;
}

static esp_err_t resolve_prop_index(local_session_t *s, const char *prop_name, uint32_t *index)
{
    int cached = -1;
    if (strcmp(prop_name, PROP_NAME_PARAMS) == 0) {
        cached = s->params_idx;
    } else if (strcmp(prop_name, PROP_NAME_CONFIG) == 0) {
        cached = s->config_idx;
    }
    if (cached >= 0) {
        *index = (uint32_t)cached;
        return ESP_OK;
    }
    uint32_t guess = (strcmp(prop_name, PROP_NAME_PARAMS) == 0) ? KNOWN_IDX_PARAMS : KNOWN_IDX_CONFIG;
    if (prop_name_is(s->ctrl, guess, prop_name) == ESP_OK) {
        *index = guess;
        cred_store_idx(s->node_id, prop_name, (int)guess);
        if (guess == KNOWN_IDX_PARAMS) {
            s->params_idx = (int)guess;
        } else {
            s->config_idx = (int)guess;
        }
        return ESP_OK;
    }
    esp_err_t err = find_prop_index(s->ctrl, prop_name, index);
    if (err != ESP_OK) {
        return err;
    }
    cred_store_idx(s->node_id, prop_name, (int)*index);
    if (strcmp(prop_name, PROP_NAME_PARAMS) == 0) {
        s->params_idx = (int)*index;
    } else if (strcmp(prop_name, PROP_NAME_CONFIG) == 0) {
        s->config_idx = (int)*index;
    }
    return ESP_OK;
}

static void session_on_ctrl_fail(local_session_t *s)
{
    /* Keep POP / sec / URL. The next handshake includes proto-ver because
     * the peer's HTTP session was reset. Drop only this device's client. */
    if (!s) {
        return;
    }
    cred_force_proto(s->node_id);
    cred_invalidate_idx(s->node_id);
    session_teardown(s);
}

static char *dup_prop_json(const esp_local_controller_prop_t *p)
{
    if (!p || !p->value || p->value_len == 0) {
        char *empty = strdup("{}");
        return empty;
    }
    char *s = malloc(p->value_len + 1);
    if (!s) {
        return NULL;
    }
    memcpy(s, p->value, p->value_len);
    s[p->value_len] = '\0';
    return s;
}

static esp_err_t get_named_prop_json_once(local_session_t *s, const char *prop_name, char **out)
{
    uint32_t idx = 0;
    esp_err_t err = resolve_prop_index(s, prop_name, &idx);
    if (err != ESP_OK) {
        session_on_ctrl_fail(s);
        return err;
    }
    esp_local_controller_prop_t *props = NULL;
    size_t n = 0;
    err = esp_local_controller_get_property_values(s->ctrl, &idx, 1, &props, &n);
    if (err != ESP_OK || n == 0 || !props) {
        session_on_ctrl_fail(s);
        return err != ESP_OK ? err : ESP_FAIL;
    }
    *out = dup_prop_json(&props[0]);
    esp_local_controller_props_free(props, n);
    if (!*out) {
        session_on_ctrl_fail(s);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t get_named_prop_json(const char *node_id, const char *prop_name, char **out)
{
    if (!node_id || !prop_name || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    local_session_t *s = NULL;
    esp_err_t err = session_ensure(node_id, &s);
    if (err != ESP_OK) {
        return err;
    }
    err = get_named_prop_json_once(s, prop_name, out);
    session_put(s);
    if (err == ESP_OK) {
        return ESP_OK;
    }
    /* Peer httpd allows one session. Re-handshake once before cloud fallback. */
    err = session_ensure(node_id, &s);
    if (err != ESP_OK) {
        return err;
    }
    err = get_named_prop_json_once(s, prop_name, out);
    session_put(s);
    return err;
}

esp_err_t app_local_ctrl_get_params(const char *node_id, char **out)
{
    return get_named_prop_json(node_id, PROP_NAME_PARAMS, out);
}

esp_err_t app_local_ctrl_get_config(const char *node_id, char **out)
{
    return get_named_prop_json(node_id, PROP_NAME_CONFIG, out);
}

esp_err_t app_local_ctrl_set_params(const char *node_id, const char *payload, char **response)
{
    if (!node_id || !payload || !response) {
        return ESP_ERR_INVALID_ARG;
    }
    *response = NULL;
    local_session_t *s = NULL;
    esp_err_t err = session_ensure(node_id, &s);
    if (err != ESP_OK) {
        return err;
    }

    /* A short HTTP timeout can fire after the peer already applied the set.
     * The cloud fallback then applies the same params again. One local
     * retry covers a peer that dropped our only httpd socket. */
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t idx = 0;
        /* RainMaker puts params at index 1. A name check reads the whole
         * property. Use the known index and only scan if the write fails. */
        if (attempt == 0 && s->params_idx < 0) {
            s->params_idx = KNOWN_IDX_PARAMS;
        }
        err = resolve_prop_index(s, PROP_NAME_PARAMS, &idx);
        if (err != ESP_OK) {
            session_on_ctrl_fail(s);
        } else {
            esp_local_controller_prop_set_t set = {
                .index = idx,
                .value = (const uint8_t *)payload,
                .value_len = strlen(payload),
            };
            err = esp_local_controller_set_property_values(s->ctrl, &set, 1);
            if (err != ESP_OK) {
                session_on_ctrl_fail(s);
            } else {
                cred_store_idx(s->node_id, PROP_NAME_PARAMS, (int)idx);
                *response = strdup("{}");
                session_put(s);
                return *response ? ESP_OK : ESP_ERR_NO_MEM;
            }
        }
        session_put(s);
        s = NULL;
        if (attempt == 0) {
            err = session_ensure(node_id, &s);
            if (err != ESP_OK) {
                return err;
            }
        }
    }
    return err;
}

#endif /* CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE */

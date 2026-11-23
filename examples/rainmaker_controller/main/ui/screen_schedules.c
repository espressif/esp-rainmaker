#include "ui.h"
#include "ui_nav.h"
#include "ui_prefetch.h"
#include "theme.h"
#include "icons.h"
#include "status_bar.h"
#include "rmaker_data.h"
#include "app_node_ctrl.h"
#include "app_user_api_ready.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "nvs.h"
#include "cJSON.h"

#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "esp_heap_caps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LV_FONT_DECLARE(ui_font_name_32);

static const char *TAG = "ui_schedules";

typedef struct {
    char *node_id;
    char *node_name;
    char *sched_id;
    char *name;
    char *raw;
    char time[8];
    char days[48];
    char action[64];
    bool enabled;
} sched_row_t;

static const char s_sched_tag;

static lv_obj_t *s_screen;
static lv_obj_t *s_list;
static lv_obj_t *s_placeholder;
static sched_row_t *s_rows;
static size_t s_rows_count;
static bool s_loading;
static bool s_fetching;
static bool s_fetch_again;
static bool s_writing;
static bool s_reload_spin;
static volatile bool s_fetch_alive;
static volatile bool s_write_alive;
static bool s_switch_fix;
static lv_obj_t *s_spin;
static SemaphoreHandle_t s_rows_mu;

#define PENDING_MAX 8
typedef struct {
    char node_id[64];
    char node_name[48];
    char sched_id[40];
    char *raw;
    bool remove;
} sched_pending_t;
static sched_pending_t s_pending[PENDING_MAX];

static void rows_mu_take(void)
{
    if (!s_rows_mu) s_rows_mu = xSemaphoreCreateMutex();
    if (s_rows_mu) xSemaphoreTake(s_rows_mu, portMAX_DELAY);
}

static void rows_mu_give(void)
{
    if (s_rows_mu) xSemaphoreGive(s_rows_mu);
}

static void append_row(const char *node_id, const char *node_name, cJSON *item);

static void rows_free(void)
{
    for (size_t i = 0; i < s_rows_count; i++) {
        free(s_rows[i].node_id);
        free(s_rows[i].node_name);
        free(s_rows[i].sched_id);
        free(s_rows[i].name);
        free(s_rows[i].raw);
    }
    free(s_rows);
    s_rows = NULL;
    s_rows_count = 0;
}

static void drop_row_locked(const char *node_id, const char *sched_id)
{
    if (!node_id || !sched_id) return;
    for (size_t i = 0; i < s_rows_count; ) {
        sched_row_t *r = &s_rows[i];
        bool same = r->node_id && r->sched_id &&
                    strcmp(r->node_id, node_id) == 0 &&
                    strcmp(r->sched_id, sched_id) == 0;
        if (!same) {
            i++;
            continue;
        }
        free(r->node_id);
        free(r->node_name);
        free(r->sched_id);
        free(r->name);
        free(r->raw);
        if (i + 1 < s_rows_count) {
            memmove(&s_rows[i], &s_rows[i + 1], (s_rows_count - i - 1) * sizeof(*s_rows));
        }
        s_rows_count--;
    }
}

static bool row_has_locked(const char *node_id, const char *sched_id)
{
    for (size_t i = 0; i < s_rows_count; i++) {
        sched_row_t *r = &s_rows[i];
        if (r->node_id && r->sched_id &&
            strcmp(r->node_id, node_id) == 0 &&
            strcmp(r->sched_id, sched_id) == 0) {
            return true;
        }
    }
    return false;
}

bool ui_schedules_has_device(const char *sched_id, const char *node_id, const char *device)
{
    if (!sched_id || !node_id || !device) return false;
    rows_mu_take();
    bool found = false;
    for (size_t i = 0; i < s_rows_count && !found; i++) {
        sched_row_t *r = &s_rows[i];
        if (!r->sched_id || !r->node_id || !r->raw) continue;
        if (strcmp(r->sched_id, sched_id) != 0 || strcmp(r->node_id, node_id) != 0) continue;
        cJSON *item = cJSON_Parse(r->raw);
        cJSON *action = cJSON_GetObjectItem(item, "action");
        if (cJSON_GetObjectItem(action, device)) found = true;
        cJSON_Delete(item);
    }
    rows_mu_give();
    return found;
}

size_t ui_schedules_node_ids(const char *sched_id, char ids[][64], size_t max)
{
    if (!sched_id || !ids || !max) return 0;
    rows_mu_take();
    size_t n = 0;
    for (size_t i = 0; i < s_rows_count && n < max; i++) {
        sched_row_t *r = &s_rows[i];
        if (!r->sched_id || !r->node_id || strcmp(r->sched_id, sched_id) != 0) continue;
        bool seen = false;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(ids[j], r->node_id) == 0) {
                seen = true;
                break;
            }
        }
        if (seen) continue;
        snprintf(ids[n], 64, "%s", r->node_id);
        n++;
    }
    rows_mu_give();
    return n;
}

bool ui_schedules_load_form(const char *sched_id, const char *prefer_node, ui_schedule_form_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "Schedule");
    out->enabled = true;
    out->power_on = true;
    out->day_mask = 0x7f;
    out->minutes = 8 * 60;
    if (!sched_id || !sched_id[0]) return false;

    rows_mu_take();
    const char *raw = NULL;
    for (size_t i = 0; i < s_rows_count; i++) {
        sched_row_t *r = &s_rows[i];
        if (!r->sched_id || !r->raw || strcmp(r->sched_id, sched_id) != 0) continue;
        if (!raw) raw = r->raw;
        if (prefer_node && prefer_node[0] && r->node_id && strcmp(r->node_id, prefer_node) == 0) {
            raw = r->raw;
            break;
        }
    }
    char *copy = raw ? strdup(raw) : NULL;
    rows_mu_give();
    if (!copy) return false;

    cJSON *item = cJSON_Parse(copy);
    free(copy);
    if (!item) return false;

    cJSON *name = cJSON_GetObjectItem(item, "name");
    if (cJSON_IsString(name) && name->valuestring && name->valuestring[0]) {
        snprintf(out->name, sizeof(out->name), "%s", name->valuestring);
    }
    cJSON *en = cJSON_GetObjectItem(item, "enabled");
    if (cJSON_IsBool(en)) out->enabled = cJSON_IsTrue(en);

    cJSON *triggers = cJSON_GetObjectItem(item, "triggers");
    cJSON *t0 = cJSON_IsArray(triggers) ? cJSON_GetArrayItem(triggers, 0) : NULL;
    if (t0) {
        cJSON *m = cJSON_GetObjectItem(t0, "m");
        if (cJSON_IsNumber(m)) {
            int mins = m->valueint;
            if (mins < 0) mins = 0;
            if (mins > 24 * 60 - 1) mins = 24 * 60 - 1;
            out->minutes = mins;
        }
        cJSON *d = cJSON_GetObjectItem(t0, "d");
        if (cJSON_IsNumber(d)) out->day_mask = d->valueint & 0x7f;
    }

    cJSON *action = cJSON_GetObjectItem(item, "action");
    if (cJSON_IsObject(action)) {
        bool saw = false;
        bool any_on = false;
        cJSON *child = NULL;
        cJSON_ArrayForEach(child, action) {
            if (!cJSON_IsObject(child)) continue;
            cJSON *power = cJSON_GetObjectItem(child, "Power");
            if (!cJSON_IsBool(power)) continue;
            saw = true;
            if (cJSON_IsTrue(power)) any_on = true;
        }
        if (saw) out->power_on = any_on;
    }
    out->found = true;
    cJSON_Delete(item);
    return true;
}

static char *s_sched_cache_text;

static void cache_save_locked(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return;
    for (size_t i = 0; i < s_rows_count; i++) {
        sched_row_t *r = &s_rows[i];
        cJSON *item = r->raw ? cJSON_Parse(r->raw) : NULL;
        if (!item || !r->node_id) {
            cJSON_Delete(item);
            continue;
        }
        cJSON *one = cJSON_CreateObject();
        if (!one) {
            cJSON_Delete(item);
            continue;
        }
        cJSON_AddStringToObject(one, "node_id", r->node_id);
        cJSON_AddStringToObject(one, "node_name", r->node_name ? r->node_name : r->node_id);
        cJSON_AddItemToObject(one, "item", item);
        cJSON_AddItemToArray(arr, one);
    }
    char *text = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!text) return;
    if (strlen(text) >= 3500) {
        free(text);
        return;
    }
    if (s_sched_cache_text && strcmp(s_sched_cache_text, text) == 0) {
        free(text);
        return;
    }
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) != ESP_OK) {
        free(text);
        return;
    }
    esp_err_t err = nvs_set_str(h, "sched_cache", text);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        free(s_sched_cache_text);
        s_sched_cache_text = text;
    } else {
        free(text);
    }
}

static void cache_load_locked(void)
{
    if (s_rows_count) return;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = 0;
    if (nvs_get_str(h, "sched_cache", NULL, &len) != ESP_OK || len < 3 || len > 4000) {
        nvs_close(h);
        return;
    }
    char *text = malloc(len);
    if (!text || nvs_get_str(h, "sched_cache", text, &len) != ESP_OK) {
        free(text);
        nvs_close(h);
        return;
    }
    nvs_close(h);
    cJSON *arr = cJSON_Parse(text);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        free(text);
        return;
    }
    cJSON *one = NULL;
    cJSON_ArrayForEach(one, arr) {
        cJSON *nid = cJSON_GetObjectItem(one, "node_id");
        cJSON *nname = cJSON_GetObjectItem(one, "node_name");
        cJSON *item = cJSON_GetObjectItem(one, "item");
        if (!cJSON_IsString(nid) || !cJSON_IsObject(item)) continue;
        append_row(nid->valuestring,
                   cJSON_IsString(nname) ? nname->valuestring : nid->valuestring,
                   item);
    }
    cJSON_Delete(arr);
    /* Seed the compare buffer so the first fetch after boot skips an
     * unchanged NVS rewrite. */
    free(s_sched_cache_text);
    s_sched_cache_text = text;
}

static void pending_clear(int i)
{
    free(s_pending[i].raw);
    memset(&s_pending[i], 0, sizeof(s_pending[i]));
}

static void pending_put(const char *node_id, const char *node_name,
                        const char *sched_id, const char *raw, bool remove)
{
    int slot = -1;
    for (int i = 0; i < PENDING_MAX; i++) {
        if (s_pending[i].sched_id[0] &&
            strcmp(s_pending[i].node_id, node_id) == 0 &&
            strcmp(s_pending[i].sched_id, sched_id) == 0) {
            slot = i;
            break;
        }
        if (slot < 0 && !s_pending[i].sched_id[0]) slot = i;
    }
    if (slot < 0) slot = 0;
    pending_clear(slot);
    snprintf(s_pending[slot].node_id, sizeof(s_pending[slot].node_id), "%s", node_id);
    snprintf(s_pending[slot].node_name, sizeof(s_pending[slot].node_name), "%s",
             node_name && node_name[0] ? node_name : node_id);
    snprintf(s_pending[slot].sched_id, sizeof(s_pending[slot].sched_id), "%s", sched_id);
    s_pending[slot].raw = raw ? strdup(raw) : NULL;
    s_pending[slot].remove = remove;
}

static void pending_merge_locked(void)
{
    for (int p = 0; p < PENDING_MAX; p++) {
        if (!s_pending[p].sched_id[0]) continue;
        bool found = row_has_locked(s_pending[p].node_id, s_pending[p].sched_id);
        if (s_pending[p].remove) {
            if (found) drop_row_locked(s_pending[p].node_id, s_pending[p].sched_id);
            pending_clear(p);
            continue;
        }
        if (found) {
            pending_clear(p);
            continue;
        }
        cJSON *item = s_pending[p].raw ? cJSON_Parse(s_pending[p].raw) : NULL;
        if (item) {
            append_row(s_pending[p].node_id, s_pending[p].node_name, item);
            cJSON_Delete(item);
        }
    }
}

/* RainMaker reports {"Schedule":{"Schedules":[...]}}, and the cloud GET
 * wraps that under "params". The array is sometimes a JSON string. */
static cJSON *as_schedule_array(cJSON *node, cJSON **owned)
{
    if (cJSON_IsArray(node)) {
        return node;
    }
    if (cJSON_IsString(node) && node->valuestring && node->valuestring[0] == '[') {
        cJSON *parsed = cJSON_Parse(node->valuestring);
        if (cJSON_IsArray(parsed)) {
            if (owned) {
                *owned = parsed;
            }
            return parsed;
        }
        cJSON_Delete(parsed);
    }
    return NULL;
}

static cJSON *find_schedule_container(cJSON *params, cJSON **owned)
{
    if (owned) {
        *owned = NULL;
    }
    if (!cJSON_IsObject(params)) {
        return NULL;
    }
    cJSON *base = params;
    cJSON *wrapped = cJSON_GetObjectItem(params, "params");
    if (cJSON_IsObject(wrapped)) {
        base = wrapped;
    }

    cJSON *direct = as_schedule_array(cJSON_GetObjectItem(base, "Schedules"), owned);
    if (direct) {
        return direct;
    }

    const char *svc_keys[] = { "Schedule", "Schedules", NULL };
    for (int k = 0; svc_keys[k]; k++) {
        cJSON *svc = cJSON_GetObjectItem(base, svc_keys[k]);
        if (!cJSON_IsObject(svc)) {
            continue;
        }
        const char *inner_keys[] = { "Schedules", "Schedule", "d", NULL };
        for (int i = 0; inner_keys[i]; i++) {
            cJSON *arr = as_schedule_array(cJSON_GetObjectItem(svc, inner_keys[i]), owned);
            if (arr) {
                return arr;
            }
        }
    }
    return NULL;
}

static void format_trigger(cJSON *item, char *time_out, size_t time_len, char *days_out, size_t days_len)
{
    snprintf(time_out, time_len, "--:--");
    snprintf(days_out, days_len, "—");
    cJSON *triggers = cJSON_GetObjectItem(item, "triggers");
    if (!cJSON_IsArray(triggers) || cJSON_GetArraySize(triggers) == 0) {
        return;
    }
    cJSON *t0 = cJSON_GetArrayItem(triggers, 0);
    if (!t0) {
        return;
    }
    cJSON *m = cJSON_GetObjectItem(t0, "m");
    if (cJSON_IsNumber(m)) {
        int mins = m->valueint;
        if (mins < 0) {
            mins = 0;
        } else if (mins > 24 * 60 - 1) {
            mins = 24 * 60 - 1;
        }
        snprintf(time_out, time_len, "%02d:%02d", mins / 60, mins % 60);
    }
    cJSON *d = cJSON_GetObjectItem(t0, "d");
    if (!cJSON_IsNumber(d)) {
        return;
    }
    /* Bit 0 is Monday, bit 6 is Sunday. 127 is every day. */
    static const char *names[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
    int mask = d->valueint & 0x7f;
    if (mask == 0x7f) {
        snprintf(days_out, days_len, "Every day");
        return;
    }
    if (mask == 0x1f) {
        snprintf(days_out, days_len, "Weekdays");
        return;
    }
    if (mask == 0x60) {
        snprintf(days_out, days_len, "Weekend");
        return;
    }
    char buf[48] = {0};
    for (int i = 0; i < 7; ) {
        if (!(mask & (1 << i))) {
            i++;
            continue;
        }
        int j = i;
        while (j + 1 < 7 && (mask & (1 << (j + 1)))) {
            j++;
        }
        if (buf[0]) {
            strcat(buf, " ");
        }
        strcat(buf, names[i]);
        if (j > i) {
            strcat(buf, "-");
            strcat(buf, names[j]);
        }
        i = j + 1;
    }
    if (buf[0]) {
        snprintf(days_out, days_len, "%s", buf);
    }
}

static void format_action(cJSON *item, char *out, size_t len)
{
    if (!out || len == 0) return;
    out[0] = '\0';
    cJSON *action = cJSON_GetObjectItem(item, "action");
    if (!cJSON_IsObject(action)) return;

    const char *scene_keys[] = { "Scenes", "Scene", NULL };
    for (int i = 0; scene_keys[i]; i++) {
        cJSON *scene = cJSON_GetObjectItem(action, scene_keys[i]);
        if (!cJSON_IsObject(scene)) continue;
        cJSON *nm = cJSON_GetObjectItem(scene, "name");
        if (!cJSON_IsString(nm)) nm = cJSON_GetObjectItem(scene, "Name");
        if (cJSON_IsString(nm) && nm->valuestring && nm->valuestring[0]) {
            snprintf(out, len, "Scene %s", nm->valuestring);
            return;
        }
    }

    bool saw_power = false;
    bool any_on = false;
    cJSON *child = NULL;
    cJSON_ArrayForEach(child, action) {
        if (!cJSON_IsObject(child)) continue;
        cJSON *power = cJSON_GetObjectItem(child, "Power");
        if (!cJSON_IsBool(power)) continue;
        saw_power = true;
        if (cJSON_IsTrue(power)) any_on = true;
    }
    if (saw_power && !any_on) snprintf(out, len, "Turn off");
    else if (saw_power) snprintf(out, len, "Turn on");
}

static bool token_has(const char *s, const char *tok)
{
    if (!s || !tok || !tok[0]) return false;
    size_t n = strlen(tok);
    const char *p = s;
    while ((p = strstr(p, tok)) != NULL) {
        bool left = (p == s) || p[-1] == ' ';
        bool right = p[n] == '\0' || p[n] == ' ';
        if (left && right) return true;
        p += n;
    }
    return false;
}

static void append_device(char *out, size_t len, const char *tok, bool *any)
{
    if (!tok || !tok[0] || !any || token_has(out, tok)) return;
    const char *sep = *any ? " \xC2\xB7 " : (out[0] ? " " : "");
    size_t used = strlen(out);
    size_t n = strlen(tok);
    size_t seplen = strlen(sep);
    if (used + seplen + n + 1 > len) return;
    if (seplen) strcat(out, sep);
    strcat(out, tok);
    *any = true;
}

static void device_shown(const char *node_id, const char *key, char *out, size_t len)
{
    snprintf(out, len, "%s", key ? key : "");
    if (!node_id || !key) return;
    rmaker_data_lock();
    size_t n = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&n);
    for (size_t i = 0; i < n; i++) {
        if (!nodes[i].id || strcmp(nodes[i].id, node_id) != 0) continue;
        for (size_t d = 0; d < nodes[i].devices_count; d++) {
            const rmaker_device_t *dev = &nodes[i].devices[d];
            if (!dev->name || strcmp(dev->name, key) != 0) continue;
            if (dev->display_name && dev->display_name[0]) {
                snprintf(out, len, "%s", dev->display_name);
            }
            rmaker_data_unlock();
            return;
        }
    }
    rmaker_data_unlock();
}

/* 1 = turn on, -1 = Power false. Brightness or hue with no Power still turns the light on. */
static int device_power(cJSON *dev)
{
    if (!cJSON_IsObject(dev)) return 0;
    cJSON *power = cJSON_GetObjectItem(dev, "Power");
    if (cJSON_IsBool(power) && cJSON_IsFalse(power)) return -1;
    return 1;
}

static void append_phrase(char *out, size_t len, const char *phrase, bool *any)
{
    if (!phrase || !phrase[0] || !any) return;
    size_t used = strlen(out);
    const char *sep = *any ? " \xC2\xB7 " : "";
    size_t seplen = strlen(sep);
    size_t n = strlen(phrase);
    if (used + seplen + n + 1 > len) return;
    if (seplen) memcpy(out + used, sep, seplen);
    memcpy(out + used + seplen, phrase, n + 1);
    *any = true;
}

static void group_action_text(const char *sched_id, char *out, size_t len)
{
    if (!out || !len) return;
    out[0] = '\0';

    char names[12][64];
    int powers[12];
    size_t nd = 0;
    bool scene = false;

    for (size_t i = 0; i < s_rows_count && !scene; i++) {
        sched_row_t *r = &s_rows[i];
        if (!sched_id || !r->sched_id || strcmp(r->sched_id, sched_id) != 0) continue;
        cJSON *item = r->raw ? cJSON_Parse(r->raw) : NULL;
        char scene_text[96];
        format_action(item, scene_text, sizeof(scene_text));
        if (strncmp(scene_text, "Scene ", 6) == 0) {
            snprintf(out, len, "%s", scene_text);
            scene = true;
        }
        cJSON *action = cJSON_GetObjectItem(item, "action");
        if (cJSON_IsObject(action) && !scene) {
            for (cJSON *ch = action->child; ch && nd < 12; ch = ch->next) {
                if (!ch->string || !cJSON_IsObject(ch)) continue;
                if (strcmp(ch->string, "Scenes") == 0 || strcmp(ch->string, "Scene") == 0) continue;
                char name[64];
                device_shown(r->node_id, ch->string, name, sizeof(name));
                if (!name[0]) continue;
                int power = device_power(ch);
                bool dup = false;
                for (size_t k = 0; k < nd; k++) {
                    if (powers[k] == power && strcmp(names[k], name) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                snprintf(names[nd], sizeof(names[nd]), "%s", name);
                powers[nd] = power;
                nd++;
            }
        }
        cJSON_Delete(item);
    }
    if (scene || nd == 0) return;

    bool all_on = true;
    bool all_off = true;
    for (size_t k = 0; k < nd; k++) {
        if (powers[k] != 1) all_on = false;
        if (powers[k] != -1) all_off = false;
    }
    /* Every device does the same thing: one verb, then the names. */
    if (all_on || all_off) {
        snprintf(out, len, "%s", all_on ? "Turn on" : "Turn off");
        bool any = false;
        for (size_t k = 0; k < nd; k++) append_device(out, len, names[k], &any);
        return;
    }
    /* Mixed: say which device turns on and which turns off. */
    bool any = false;
    for (size_t k = 0; k < nd; k++) {
        char name[64];
        char phrase[80];
        memcpy(name, names[k], sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
        if (powers[k] == 1) snprintf(phrase, sizeof(phrase), "Turn on %s", name);
        else if (powers[k] == -1) snprintf(phrase, sizeof(phrase), "Turn off %s", name);
        else snprintf(phrase, sizeof(phrase), "%s", name);
        append_phrase(out, len, phrase, &any);
    }
}

static void append_row(const char *node_id, const char *node_name, cJSON *item)
{
    cJSON *id = cJSON_GetObjectItem(item, "id");
    if (!id || !cJSON_IsString(id) || !id->valuestring) {
        return;
    }
    sched_row_t *n = realloc(s_rows, (s_rows_count + 1) * sizeof(*s_rows));
    if (!n) {
        return;
    }
    s_rows = n;
    sched_row_t *r = &s_rows[s_rows_count];
    memset(r, 0, sizeof(*r));
    r->node_id = strdup(node_id);
    r->node_name = strdup(node_name ? node_name : node_id);
    r->sched_id = strdup(id->valuestring);
    cJSON *name = cJSON_GetObjectItem(item, "name");
    r->name = strdup((name && cJSON_IsString(name) && name->valuestring) ? name->valuestring : "Schedule");
    cJSON *en = cJSON_GetObjectItem(item, "enabled");
    r->enabled = !en || !cJSON_IsBool(en) || cJSON_IsTrue(en);
    format_trigger(item, r->time, sizeof(r->time), r->days, sizeof(r->days));
    format_action(item, r->action, sizeof(r->action));
    r->raw = cJSON_PrintUnformatted(item);
    s_rows_count++;
}

/* Keep the stored schedule (name, action, triggers) and only flip
 * enabled. The wire payload for a switch is just id + operation. */
static void set_raw_enabled(sched_row_t *row, bool on)
{
    if (!row) return;
    row->enabled = on;
    if (!row->raw) return;
    cJSON *item = cJSON_Parse(row->raw);
    if (!item) return;
    cJSON_DeleteItemFromObject(item, "operation");
    cJSON_DeleteItemFromObject(item, "enabled");
    cJSON_AddBoolToObject(item, "enabled", on);
    char *stored = cJSON_PrintUnformatted(item);
    cJSON_Delete(item);
    if (!stored) return;
    free(row->raw);
    row->raw = stored;
}

static void render_rows(void);
static void start_fetch(bool quiet);
static void show_spin(const char *text);
static void hide_spin(void);

static void fetch_done_async(void *unused)
{
    (void)unused;
    s_fetching = false;
    s_loading = false;
    render_rows();
    if (s_fetch_again) {
        start_fetch(!s_reload_spin);
        return;
    }
    if (s_reload_spin) {
        s_reload_spin = false;
        hide_spin();
    }
}

static void fetch_once(void)
{
    s_fetch_alive = true;
    bool ready = false;
    for (int i = 0; i < 15 && !ready; i++) {
        if (app_user_api_ensure_ready() == ESP_OK) ready = true;
        else vTaskDelay(pdMS_TO_TICKS(1000));
    }

    int empty_tries = 0;
    do {
        s_fetch_again = false;
        if (!ready) break;

        rmaker_data_lock();
        size_t ncount = 0;
        const rmaker_node_t *nodes = rmaker_data_nodes(&ncount);
        typedef struct { char *id; char *name; } nid_t;
        nid_t *ids = calloc(ncount ? ncount : 1, sizeof(*ids));
        size_t nid_n = 0;
        for (size_t i = 0; i < ncount && ids; i++) {
            if (!nodes[i].id) continue;
            ids[nid_n].id = strdup(nodes[i].id);
            ids[nid_n].name = strdup(nodes[i].name ? nodes[i].name : nodes[i].id);
            nid_n++;
        }
        rmaker_data_unlock();

        if (nid_n == 0) {
            free(ids);
            if (empty_tries++ < 8) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            ESP_LOGW(TAG, "no nodes for schedules");
            break;
        }
        empty_tries = 0;

        cJSON *found = cJSON_CreateArray();
        bool any_ok = false;
        for (size_t i = 0; i < nid_n; i++) {
            char *params = NULL;
            size_t added = 0;
            if (app_node_ctrl_get_node_params(ids[i].id, &params) == ESP_OK && params) {
                any_ok = true;
                cJSON *root = cJSON_Parse(params);
                cJSON *owned = NULL;
                cJSON *arr = find_schedule_container(root, &owned);
                if (!arr) {
                    cJSON_Delete(owned);
                    cJSON_Delete(root);
                    owned = NULL;
                    root = NULL;
                    free(params);
                    params = NULL;
                    if (app_node_ctrl_get_node_params_cloud(ids[i].id, &params) == ESP_OK && params) {
                        root = cJSON_Parse(params);
                        arr = find_schedule_container(root, &owned);
                    }
                }
                if (arr && found) {
                    cJSON *it = NULL;
                    cJSON_ArrayForEach(it, arr) {
                        cJSON *one = cJSON_CreateObject();
                        cJSON *copy = cJSON_Duplicate(it, true);
                        if (!one || !copy) {
                            cJSON_Delete(one);
                            cJSON_Delete(copy);
                            continue;
                        }
                        cJSON_AddStringToObject(one, "node_id", ids[i].id);
                        cJSON_AddStringToObject(one, "node_name", ids[i].name);
                        cJSON_AddItemToObject(one, "item", copy);
                        cJSON_AddItemToArray(found, one);
                        added++;
                    }
                }
                cJSON_Delete(owned);
                cJSON_Delete(root);
            } else {
                ESP_LOGW(TAG, "%s params fetch failed", ids[i].id);
            }
            ESP_LOGI(TAG, "%s schedules %u", ids[i].id, (unsigned)added);
            free(params);
            free(ids[i].id);
            free(ids[i].name);
        }
        free(ids);

        if (any_ok) {
            rows_mu_take();
            rows_free();
            if (found) {
                cJSON *one = NULL;
                cJSON_ArrayForEach(one, found) {
                    cJSON *nid = cJSON_GetObjectItem(one, "node_id");
                    cJSON *nname = cJSON_GetObjectItem(one, "node_name");
                    cJSON *item = cJSON_GetObjectItem(one, "item");
                    if (!cJSON_IsString(nid) || !cJSON_IsObject(item)) continue;
                    append_row(nid->valuestring,
                               cJSON_IsString(nname) ? nname->valuestring : nid->valuestring,
                               item);
                }
            }
            pending_merge_locked();
            cache_save_locked();
            rows_mu_give();
        }
        cJSON_Delete(found);
    } while (s_fetch_again);

    s_fetch_alive = false;
    bsp_display_lock(0);
    lv_async_call(fetch_done_async, NULL);
    bsp_display_unlock();
}

void ui_schedules_note_write(const char *node_id, const char *payload)
{
    if (!node_id || !node_id[0] || !payload) return;
    cJSON *root = cJSON_Parse(payload);
    cJSON *owned = NULL;
    cJSON *arr = find_schedule_container(root, &owned);
    if (!arr) {
        cJSON_Delete(owned);
        cJSON_Delete(root);
        return;
    }
    const char *node_name = node_id;
    rmaker_data_lock();
    size_t ncount = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&ncount);
    for (size_t i = 0; i < ncount; i++) {
        if (nodes[i].id && strcmp(nodes[i].id, node_id) == 0 && nodes[i].name && nodes[i].name[0]) {
            node_name = nodes[i].name;
            break;
        }
    }
    char name_copy[48];
    snprintf(name_copy, sizeof(name_copy), "%s", node_name);
    rmaker_data_unlock();

    rows_mu_take();
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        cJSON *id = cJSON_GetObjectItem(it, "id");
        if (!cJSON_IsString(id) || !id->valuestring) continue;
        cJSON *op = cJSON_GetObjectItem(it, "operation");
        const char *opstr = (cJSON_IsString(op) && op->valuestring) ? op->valuestring : NULL;
        bool remove = opstr && strcmp(opstr, "remove") == 0;
        /* enable/disable carry only the id. Replacing the row with that
         * object would drop the name, action, and triggers. */
        if (opstr && (strcmp(opstr, "enable") == 0 || strcmp(opstr, "disable") == 0)) {
            bool on = strcmp(opstr, "enable") == 0;
            for (size_t i = 0; i < s_rows_count; i++) {
                sched_row_t *row = &s_rows[i];
                if (!row->node_id || strcmp(row->node_id, node_id) != 0) continue;
                if (!row->sched_id || strcmp(row->sched_id, id->valuestring) != 0) continue;
                set_raw_enabled(row, on);
            }
            continue;
        }
        char *raw = cJSON_PrintUnformatted(it);
        pending_put(node_id, name_copy, id->valuestring, raw, remove);
        free(raw);
        drop_row_locked(node_id, id->valuestring);
        if (!remove) append_row(node_id, name_copy, it);
    }
    cache_save_locked();
    rows_mu_give();
    cJSON_Delete(owned);
    cJSON_Delete(root);
}

static void drop_node_locked(const char *node_id)
{
    if (!node_id) return;
    for (size_t i = 0; i < s_rows_count; ) {
        if (s_rows[i].node_id && strcmp(s_rows[i].node_id, node_id) == 0 && s_rows[i].sched_id) {
            drop_row_locked(node_id, s_rows[i].sched_id);
            continue;
        }
        i++;
    }
}

static void reported_paint_async(void *unused)
{
    (void)unused;
    if (!s_screen || !lv_obj_is_valid(s_screen)) return;
    if (lv_screen_active() != s_screen) return;
    s_loading = false;
    render_rows();
}

void ui_schedules_apply_reported(const char *node_id, const char *schedules_json)
{
    if (!node_id || !node_id[0] || !schedules_json) return;
    cJSON *arr = cJSON_Parse(schedules_json);
    if (cJSON_IsString(arr) && arr->valuestring && arr->valuestring[0] == '[') {
        cJSON *parsed = cJSON_Parse(arr->valuestring);
        cJSON_Delete(arr);
        arr = parsed;
    }
    if (!cJSON_IsArray(arr)) {
        ESP_LOGW(TAG, "mqtt schedules for %s are not an array", node_id);
        cJSON_Delete(arr);
        return;
    }

    const char *node_name = node_id;
    rmaker_data_lock();
    size_t ncount = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&ncount);
    for (size_t i = 0; i < ncount; i++) {
        if (nodes[i].id && strcmp(nodes[i].id, node_id) == 0 && nodes[i].name && nodes[i].name[0]) {
            node_name = nodes[i].name;
            break;
        }
    }
    char name_copy[48];
    snprintf(name_copy, sizeof(name_copy), "%s", node_name);
    rmaker_data_unlock();

    rows_mu_take();
    drop_node_locked(node_id);
    for (int p = 0; p < PENDING_MAX; p++) {
        if (s_pending[p].sched_id[0] && strcmp(s_pending[p].node_id, node_id) == 0) {
            pending_clear(p);
        }
    }
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        append_row(node_id, name_copy, it);
    }
    cache_save_locked();
    rows_mu_give();
    ESP_LOGI(TAG, "mqtt schedules %s -> %d", node_id, cJSON_GetArraySize(arr));
    cJSON_Delete(arr);

    bsp_display_lock(0);
    lv_async_call(reported_paint_async, NULL);
    bsp_display_unlock();
}

static void on_row_clicked(lv_event_t *e)
{
    sched_row_t *r = lv_event_get_user_data(e);
    if (r && !s_writing) {
        ui_show_schedule_detail(r->node_id, r->sched_id);
    }
}

static void on_add_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_schedule_detail(NULL, NULL);
}

static void on_back_clicked(lv_event_t *e)
{
    (void)e;
    ui_show_home();
}

static void on_screen_deleted(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != s_screen) return;
    s_screen = NULL;
    s_list = NULL;
    s_placeholder = NULL;
    s_reload_spin = false;
    hide_spin();
}

static bool text_has_cjk(const char *s)
{
    if (!s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 0x80) return true;
    }
    return false;
}

typedef struct {
    char node_id[64];
    char *payload;
    bool ok;
} tog_one_t;

typedef struct {
    tog_one_t *ones;
    size_t n;
} tog_batch_t;

static void toggle_done_async(void *arg)
{
    tog_batch_t *job = arg;
    if (job) {
        for (size_t i = 0; i < job->n; i++) {
            if (job->ones[i].ok && job->ones[i].payload) {
                ui_schedules_note_write(job->ones[i].node_id, job->ones[i].payload);
            }
            free(job->ones[i].payload);
        }
        free(job->ones);
        free(job);
    }
    s_writing = false;
    render_rows();
    if (s_fetch_again && !s_fetching) {
        bool reload = s_reload_spin;
        if (!reload) hide_spin();
        start_fetch(!reload);
        return;
    }
    if (!s_fetching) hide_spin();
}

static void toggle_once(tog_batch_t *job)
{
    s_write_alive = true;
    if (job && app_user_api_ensure_ready() == ESP_OK) {
        for (size_t i = 0; i < job->n; i++) {
            char *resp = NULL;
            esp_err_t err = app_node_ctrl_set_node_params(job->ones[i].node_id, job->ones[i].payload, &resp);
            job->ones[i].ok = (err == ESP_OK);
            ESP_LOGI(TAG, "toggle schedule %s: %s %s", job->ones[i].node_id,
                     esp_err_to_name(err), resp ? resp : "");
            free(resp);
        }
    }
    s_write_alive = false;
    bsp_display_lock(0);
    lv_async_call(toggle_done_async, job);
    bsp_display_unlock();
}

/* Fetch and enable/disable share one PSRAM stack. Creating a new 12 KB
 * internal task per tap failed once internal RAM was fragmented, so Save,
 * Delete and the enable switch all looked dead until reboot.
 * This is safe on Tab5 because sdkconfig.defaults.esp32p4 sets
 * CONFIG_SPIRAM_XIP_FROM_PSRAM=y (SPIRAM_FETCH_INSTRUCTIONS /
 * SPIRAM_RODATA → SPI_FLASH_CACHE_NO_DISABLE): NVS writes from this
 * worker take a mutex and do not suspend the cache under a PSRAM stack.
 * Without XIP the first schedule fetch panics in
 * esp_task_stack_is_sane_cache_disabled(). */
typedef struct {
    uint8_t kind; /* 1 = fetch, 2 = toggle */
    tog_batch_t *toggle;
} sched_work_t;

static QueueHandle_t s_work_q;

static void sched_worker(void *arg)
{
    (void)arg;
    for (;;) {
        sched_work_t msg = {0};
        if (xQueueReceive(s_work_q, &msg, portMAX_DELAY) != pdTRUE) continue;
        if (msg.kind == 1) fetch_once();
        else if (msg.kind == 2) toggle_once(msg.toggle);
    }
}

static bool ensure_sched_worker(void)
{
    if (s_work_q) return true;
    s_work_q = xQueueCreate(4, sizeof(sched_work_t));
    if (!s_work_q) return false;
    /* PSRAM stack: see the note above. Needs SPIRAM_XIP_FROM_PSRAM so NVS
     * flash writes do not suspend the cache under this task. */
    if (xTaskCreatePinnedToCoreWithCaps(sched_worker, "sched_work", 20480, NULL, 4, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "schedule worker failed, internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        vQueueDelete(s_work_q);
        s_work_q = NULL;
        return false;
    }
    return true;
}

static void on_switch_event(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    if (lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED) return;
    if (s_switch_fix) return;
    sched_row_t *r = lv_event_get_user_data(e);
    lv_obj_t *sw = lv_event_get_target(e);
    /* A fetch in progress must not eat the tap. The node-ctrl lock
     * runs this write after the fetch. Only a write already in flight
     * is ignored, and the switch is put back. */
    if (!r || !r->raw || !r->node_id || (s_writing && s_write_alive)) {
        s_switch_fix = true;
        if (sw && r) {
            if (r->enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
            else lv_obj_remove_state(sw, LV_STATE_CHECKED);
        }
        s_switch_fix = false;
        return;
    }
    if (s_writing && !s_write_alive) {
        s_writing = false;
    }
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    tog_one_t *ones = NULL;
    size_t n = 0;
    size_t cap = 0;
    for (size_t i = 0; i < s_rows_count; i++) {
        sched_row_t *row = &s_rows[i];
        if (!row->sched_id || !r->sched_id || strcmp(row->sched_id, r->sched_id) != 0) continue;
        if (!row->raw || !row->node_id) continue;
        /* The schedule service ignores enabled inside an edit. A switch
         * is enable or disable, and the object is only the id. */
        cJSON *root = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        cJSON *schedule = cJSON_CreateObject();
        cJSON *item = cJSON_CreateObject();
        if (!root || !arr || !schedule || !item) {
            cJSON_Delete(item);
            cJSON_Delete(arr);
            cJSON_Delete(schedule);
            cJSON_Delete(root);
            continue;
        }
        cJSON_AddStringToObject(item, "id", row->sched_id);
        cJSON_AddStringToObject(item, "operation", on ? "enable" : "disable");
        cJSON_AddItemToArray(arr, item);
        cJSON_AddItemToObject(schedule, "Schedules", arr);
        cJSON_AddItemToObject(root, "Schedule", schedule);
        char *payload = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!payload) continue;
        if (n >= cap) {
            size_t nc = cap ? cap * 2 : 4;
            tog_one_t *grown = realloc(ones, nc * sizeof(*ones));
            if (!grown) {
                free(payload);
                break;
            }
            ones = grown;
            cap = nc;
        }
        memset(&ones[n], 0, sizeof(ones[n]));
        snprintf(ones[n].node_id, sizeof(ones[n].node_id), "%s", row->node_id);
        ones[n].payload = payload;
        n++;
    }
    if (!n) {
        free(ones);
        s_switch_fix = true;
        if (sw && r) {
            if (r->enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
            else lv_obj_remove_state(sw, LV_STATE_CHECKED);
        }
        s_switch_fix = false;
        return;
    }
    tog_batch_t *job = calloc(1, sizeof(*job));
    if (!job) {
        for (size_t i = 0; i < n; i++) free(ones[i].payload);
        free(ones);
        s_switch_fix = true;
        if (r->enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
        else lv_obj_remove_state(sw, LV_STATE_CHECKED);
        s_switch_fix = false;
        return;
    }
    job->ones = ones;
    job->n = n;
    s_writing = true;
    s_write_alive = true;
    show_spin("Updating");
    sched_work_t msg = { .kind = 2, .toggle = job };
    if (!ensure_sched_worker() || xQueueSend(s_work_q, &msg, 0) != pdTRUE) {
        ESP_LOGE(TAG, "schedule toggle not queued");
        s_writing = false;
        s_write_alive = false;
        hide_spin();
        for (size_t i = 0; i < n; i++) free(ones[i].payload);
        free(ones);
        free(job);
        s_switch_fix = true;
        if (r->enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
        else lv_obj_remove_state(sw, LV_STATE_CHECKED);
        s_switch_fix = false;
    }
}

static void render_rows(void)
{
    if (!s_list || !lv_obj_is_valid(s_list)) {
        return;
    }
    lv_obj_clean(s_list);
    if (s_loading) {
        s_placeholder = lv_label_create(s_list);
        lv_label_set_text(s_placeholder, "Loading schedules...");
        lv_obj_set_style_text_color(s_placeholder, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(s_placeholder, &lv_font_montserrat_24, 0);
        return;
    }
    if (s_rows_count == 0) {
        s_placeholder = lv_label_create(s_list);
        lv_label_set_text(s_placeholder, "No schedules yet.");
        lv_obj_set_style_text_color(s_placeholder, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(s_placeholder, &lv_font_montserrat_24, 0);
        return;
    }
    for (size_t i = 0; i < s_rows_count; i++) {
        sched_row_t *r = &s_rows[i];
        bool earlier = false;
        for (size_t j = 0; j < i; j++) {
            if (s_rows[j].sched_id && r->sched_id && strcmp(s_rows[j].sched_id, r->sched_id) == 0) {
                earlier = true;
                break;
            }
        }
        if (earlier) continue;
        char act_buf[256];
        group_action_text(r->sched_id, act_buf, sizeof(act_buf));
        lv_obj_t *row = lv_obj_create(s_list);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(row, UI_COLOR_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_pad_hor(row, 20, 0);
        lv_obj_set_style_pad_ver(row, 16, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(0x66BB6A), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 16, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_row_clicked, LV_EVENT_CLICKED, r);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *col = lv_obj_create(row);
        lv_obj_remove_style_all(col);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(col, 4, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *title = lv_label_create(col);
        lv_label_set_text(title, r->name ? r->name : "Schedule");
        lv_obj_set_width(title, LV_PCT(100));
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
        lv_obj_set_style_text_font(title,
            text_has_cjk(r->name) ? &ui_font_name_32 : &lv_font_montserrat_32, 0);
        lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

        char when[72];
        if (r->days[0] && strcmp(r->days, "—") != 0) {
            snprintf(when, sizeof(when), "%s  %s", r->time, r->days);
        } else {
            snprintf(when, sizeof(when), "%s", r->time);
        }
        lv_obj_t *sub = lv_label_create(col);
        lv_label_set_text(sub, when);
        lv_obj_set_width(sub, LV_PCT(100));
        lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(sub, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(sub, text_has_cjk(when) ? &ui_font_name_32 : &lv_font_montserrat_32, 0);
        lv_obj_remove_flag(sub, LV_OBJ_FLAG_CLICKABLE);

        const char *act = act_buf[0] ? act_buf : (r->action[0] ? r->action : "");
        lv_obj_t *action = lv_label_create(col);
        lv_label_set_text(action, act);
        lv_obj_set_width(action, LV_PCT(100));
        lv_label_set_long_mode(action, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(action, UI_COLOR_TEXT_DIM, 0);
        lv_obj_set_style_text_font(action,
            text_has_cjk(act) ? &ui_font_name_32 : &lv_font_montserrat_32, 0);
        lv_obj_remove_flag(action, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *sw = lv_switch_create(row);
        lv_obj_set_size(sw, 84, 46);
        if (r->enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(sw, lv_color_hex(0x66BB6A), LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_add_event_cb(sw, on_switch_event, LV_EVENT_CLICKED, r);
        lv_obj_add_event_cb(sw, on_switch_event, LV_EVENT_VALUE_CHANGED, r);
    }
}

static void hide_spin(void)
{
    if (s_spin && lv_obj_is_valid(s_spin)) lv_obj_delete(s_spin);
    s_spin = NULL;
}

static void show_spin(const char *text)
{
    hide_spin();
    s_spin = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_spin);
    lv_obj_set_size(s_spin, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_spin, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_spin, LV_OPA_50, 0);
    lv_obj_add_flag(s_spin, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_spin, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *spin = lv_spinner_create(s_spin);
    lv_obj_set_size(spin, 84, 84);
    lv_spinner_set_anim_params(spin, 900, 70);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x2A3348), LV_PART_MAIN);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x66BB6A), LV_PART_INDICATOR);
    lv_obj_align(spin, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *lbl = lv_label_create(s_spin);
    lv_label_set_text(lbl, text ? text : "Refreshing");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 48);
    lv_obj_move_foreground(s_spin);
}

static void start_fetch(bool quiet)
{
    if (!quiet) s_reload_spin = true;
    /* A flag left true after its task already exited used to make Reload
     * and the enable switch do nothing until reboot. */
    if (s_fetching && !s_fetch_alive) {
        ESP_LOGW(TAG, "schedule fetch flag was stuck");
        s_fetching = false;
    }
    if (s_writing && !s_write_alive) {
        ESP_LOGW(TAG, "schedule write flag was stuck");
        s_writing = false;
    }
    if (s_fetching || s_writing) {
        s_fetch_again = true;
        if (s_reload_spin) show_spin("Refreshing");
        return;
    }
    s_fetching = true;
    if (s_reload_spin) {
        bsp_display_lock(0);
        s_loading = true;
        show_spin("Refreshing");
        render_rows();
        bsp_display_unlock();
    }
    sched_work_t msg = { .kind = 1 };
    s_fetch_alive = true;
    if (!ensure_sched_worker() || xQueueSend(s_work_q, &msg, 0) != pdTRUE) {
        ESP_LOGE(TAG, "schedule fetch not queued");
        s_fetch_alive = false;
        s_fetching = false;
        if (s_reload_spin) {
            s_reload_spin = false;
            bsp_display_lock(0);
            s_loading = false;
            hide_spin();
            render_rows();
            bsp_display_unlock();
        }
    }
}

void ui_schedules_prefetch(void)
{
    start_fetch(true);
}

static void on_reload_clicked(lv_event_t *e)
{
    (void)e;
    start_fetch(false);
}

static void build_schedules(void)
{
    s_screen = lv_obj_create(NULL);
    lv_obj_set_user_data(s_screen, (void *)&s_sched_tag);
    lv_obj_add_event_cb(s_screen, on_screen_deleted, LV_EVENT_DELETE, NULL);
    ui_theme_apply_root(s_screen);
    ui_theme_add_accent_strip(s_screen, lv_color_hex(0x66BB6A));
    ui_status_bar_create(s_screen, "Home  >  Schedules");

    lv_obj_t *back = ui_theme_make_back_btn(s_screen, on_back_clicked);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 80);

    lv_obj_t *reload = lv_button_create(s_screen);
    ui_theme_style_back_btn(reload);
    lv_obj_align(reload, LV_ALIGN_TOP_RIGHT, 0, 80);
    lv_obj_add_event_cb(reload, on_reload_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reload_lbl = lv_label_create(reload);
    lv_label_set_text(reload_lbl, "Reload");
    lv_obj_center(reload_lbl);

    lv_obj_t *title = lv_label_create(s_screen);
    lv_label_set_text(title, "Schedules");
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);
    lv_obj_align_to(title, back, LV_ALIGN_OUT_RIGHT_MID, 24, 0);

    lv_obj_t *add = lv_button_create(s_screen);
    lv_obj_set_size(add, LV_PCT(100), 72);
    lv_obj_align(add, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(add, lv_color_hex(0x66BB6A), 0);
    lv_obj_set_style_bg_opa(add, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(add, 16, 0);
    lv_obj_set_style_shadow_width(add, 0, 0);
    lv_obj_add_event_cb(add, on_add_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *add_lbl = lv_label_create(add);
    lv_label_set_text(add_lbl, "+ New schedule");
    lv_obj_set_style_text_font(add_lbl, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(add_lbl, lv_color_hex(0x0B0E14), 0);
    lv_obj_center(add_lbl);

    s_list = lv_obj_create(s_screen);
    lv_obj_set_size(s_list, LV_PCT(100), 380);
    lv_obj_align(s_list, LV_ALIGN_TOP_LEFT, 0, 168);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 12, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
}

void ui_show_schedules(void)
{
    ui_set_settings_back(ui_show_schedules);
    bsp_display_lock(0);
    if (!s_screen || !lv_obj_is_valid(s_screen) ||
        lv_obj_get_user_data(s_screen) != (void *)&s_sched_tag) {
        s_screen = NULL;
        s_list = NULL;
        build_schedules();
    }
    ui_nav_load(s_screen);
    rows_mu_take();
    if (s_rows_count == 0) cache_load_locked();
    rows_mu_give();
    s_loading = false;
    render_rows();
    bsp_display_unlock();
    ESP_LOGI(TAG, "open schedules");
}

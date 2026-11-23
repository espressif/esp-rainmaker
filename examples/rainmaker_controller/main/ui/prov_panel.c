#include "prov_panel.h"
#include "ui.h"

#include "lvgl.h"
#include "esp_log.h"
#include "esp_event.h"
// esp_wifi.h is the umbrella that pulls in WIFI_EVENT, wifi_event_sta_connected_t,
// etc. Works with esp_wifi_remote too (the remote layer injects matching types).
#include "esp_wifi.h"
#include "esp_netif_types.h"
#include "esp_netif_ip_addr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "bsp/m5stack_tab5.h"

#include "app_network.h"
#include "esp_rmaker_common_events.h"
#include "esp_rmaker_auth_service.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "ui_prov_panel";

typedef enum {
    PHASE_INIT = 0,
    PHASE_PROVISIONING,
    PHASE_PROV_TIMEOUT,        // BLE prov mgr stopped after timeout
    PHASE_WIFI_CONNECTING,
    PHASE_WIFI_CONNECTED,
    PHASE_WIFI_DISCONNECTED,
} phase_t;

// Cached state. Written by event-loop callbacks, read by refresh_cb on
// the LVGL task. Mutex guards the whole bundle so we don't race a memcpy
// against a snapshot.
static SemaphoreHandle_t s_lock = NULL;
static phase_t           s_phase = PHASE_INIT;
static char              s_qr[256];
static char              s_dev_name[40];
static char              s_pop[20];
static char              s_ssid[33];
static char              s_ip[16];
// MQTT (device cloud link) and user-token (controller HTTP auth) are
// independent: MQTT is tied to device creds in fctry, comes/goes with
// network; the user token is delivered via MQTT but can be invalidated
// remotely without touching MQTT. Track both to drive an honest status
// line at PHASE_WIFI_CONNECTED.
static bool              s_mqtt_up        = false;
static bool              s_token_received = false;
/* Set when the QR is shown (or provisioning times out) and cleared on the
 * first DHCP lease. Keeps the setup page up while STA is still joining,
 * including the case where STA_START would otherwise look like a normal
 * already-provisioned boot. */
static bool              s_setup_pending  = false;

// Subscribers notified after every refresh (event-driven, no polling).
// Bounded array so we don't malloc on every subscribe/unsubscribe; 4
// slots is enough for the current consumers (status bar + settings page)
// with headroom.
#define UI_PROV_SUBSCRIBERS_MAX 4
static ui_prov_panel_change_cb_t s_subs[UI_PROV_SUBSCRIBERS_MAX];

static inline void state_lock(void)   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static inline void state_unlock(void) { xSemaphoreGive(s_lock); }

static ui_prov_route_t route_from_state(phase_t phase, bool setup_pending)
{
    if (setup_pending || phase == PHASE_PROV_TIMEOUT) {
        return UI_PROV_ROUTE_SETUP;
    }
    if (phase == PHASE_INIT) {
        return UI_PROV_ROUTE_WAIT;
    }
    return UI_PROV_ROUTE_HOME;
}

static void refresh_cb(void *unused)
{
    (void)unused;

    /* Status bar, Settings, and the setup page all repaint from here.
     * Routing runs after the callbacks so a subscriber can unsubscribe
     * itself without the new screen's callback running in this pass. */
    for (int i = 0; i < UI_PROV_SUBSCRIBERS_MAX; i++) {
        if (s_subs[i]) s_subs[i]();
    }
    ui_route_network_phase();
}

// LV_USE_OS=NONE in this build, so lv_async_call's allocations and timer
// list operations are not thread-safe. Hold the BSP display lock (which is
// esp_lvgl_port's recursive mutex) to serialise with the LVGL task while
// queueing the async callback.
static void schedule_refresh(void)
{
    bsp_display_lock(0);
    lv_async_call(refresh_cb, NULL);
    bsp_display_unlock();
}

static void on_app_network_event(void *arg, esp_event_base_t base,
                                 int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == APP_NETWORK_EVENT_QR_DISPLAY) {
        const char *payload = (const char *)data;
        char *dev_name = app_network_get_device_service_name();
        char *pop      = app_network_get_device_pop_default();

        state_lock();
        s_phase = PHASE_PROVISIONING;
        s_setup_pending = true;
        if (payload) {
            strlcpy(s_qr, payload, sizeof(s_qr));
        }
        if (dev_name) {
            strlcpy(s_dev_name, dev_name, sizeof(s_dev_name));
        }
        if (pop) {
            strlcpy(s_pop, pop, sizeof(s_pop));
        }
        state_unlock();

        free(dev_name);
        free(pop);
        schedule_refresh();
    } else if (id == APP_NETWORK_EVENT_PROV_TIMEOUT) {
        // BLE prov manager stopped after the configured timeout
        // (CONFIG_APP_NETWORK_PROV_TIMEOUT_PERIOD, default 30 min).
        // Replace the QR with a "timed out" message; user must reboot
        // to try again. Only meaningful if we never made it past
        // PROVISIONING; if we already connected, ignore.
        state_lock();
        if (s_phase == PHASE_PROVISIONING || s_phase == PHASE_INIT) {
            s_phase = PHASE_PROV_TIMEOUT;
            s_setup_pending = true;
            s_qr[0] = '\0';   // drop the (now-stale) QR payload
        }
        state_unlock();
        schedule_refresh();
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base,
                          int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == WIFI_EVENT_STA_START) {
        // Move out of PHASE_INIT as soon as the station begins. Without
        // this, an already-provisioned device with an unreachable AP would
        // stay on "Initialising" until the first DISCONNECTED arrives.
        state_lock();
        if (s_phase == PHASE_INIT || s_phase == PHASE_PROVISIONING) {
            s_phase = PHASE_WIFI_CONNECTING;
        }
        state_unlock();
        schedule_refresh();
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *ev = data;
        size_t n = ev->ssid_len < sizeof(s_ssid) - 1 ? ev->ssid_len
                                                    : sizeof(s_ssid) - 1;
        state_lock();
        s_phase = PHASE_WIFI_CONNECTING;
        memcpy(s_ssid, ev->ssid, n);
        s_ssid[n] = '\0';
        state_unlock();
        schedule_refresh();
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        state_lock();
        s_phase = PHASE_WIFI_DISCONNECTED;
        state_unlock();
        schedule_refresh();
    }
}

static void on_ip_event(void *arg, esp_event_base_t base,
                        int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id != IP_EVENT_STA_GOT_IP) {
        return;
    }
    ip_event_got_ip_t *ev = data;
    state_lock();
    s_phase = PHASE_WIFI_CONNECTED;
    s_setup_pending = false;
    snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
    state_unlock();
    schedule_refresh();
}

static void on_rmaker_common_event(void *arg, esp_event_base_t base,
                                   int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    if (id == RMAKER_MQTT_EVENT_CONNECTED) {
        state_lock();
        s_mqtt_up = true;
        state_unlock();
        schedule_refresh();
    } else if (id == RMAKER_MQTT_EVENT_DISCONNECTED) {
        state_lock();
        s_mqtt_up = false;
        state_unlock();
        schedule_refresh();
    }
}

static void on_auth_service_event(void *arg, esp_event_base_t base,
                                  int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    if (id == RMAKER_AUTH_SERVICE_EVENT_TOKEN_RECEIVED) {
        // Fresh token push from the phone app (just provisioned, or
        // rotated remotely).
        state_lock();
        s_token_received = true;
        state_unlock();
        schedule_refresh();
    } else if (id == RMAKER_AUTH_SERVICE_EVENT_ENABLED) {
        // Already-provisioned reboot: the token is loaded from NVS but
        // TOKEN_RECEIVED doesn't fire (the auth service only posts that
        // on a param write). Check directly here so the home screen
        // stops saying "Awaiting sign-in" when a token is in fact present.
        char *tok = NULL;
        if (esp_rmaker_auth_service_get_user_token(&tok) == ESP_OK && tok) {
            state_lock();
            s_token_received = true;
            state_unlock();
            schedule_refresh();
        }
        free(tok);
    }
}

void ui_prov_panel_init(void)
{
    if (s_lock) {
        return;
    }
    s_lock = xSemaphoreCreateMutex();

    // app_network_init() also creates the default loop, but it runs later
    // inside network_task. Without this, our handler registrations below
    // would silently fail with ESP_ERR_INVALID_STATE and we'd never see
    // any events. ESP_ERR_INVALID_STATE here means "already created" —
    // safe to ignore.
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default: %s", esp_err_to_name(err));
        return;
    }

    err  = esp_event_handler_register(APP_NETWORK_EVENT, ESP_EVENT_ANY_ID,
                                      on_app_network_event, NULL);
    err |= esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                      on_wifi_event, NULL);
    err |= esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                      on_ip_event, NULL);
    err |= esp_event_handler_register(RMAKER_COMMON_EVENT, ESP_EVENT_ANY_ID,
                                      on_rmaker_common_event, NULL);
    err |= esp_event_handler_register(RMAKER_AUTH_SERVICE_EVENT, ESP_EVENT_ANY_ID,
                                      on_auth_service_event, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "handler register failed: 0x%x", (unsigned)err);
    } else {
        ESP_LOGI(TAG, "init: handlers registered");
    }
}

ui_prov_route_t ui_prov_panel_route(void)
{
    if (!s_lock) {
        return UI_PROV_ROUTE_WAIT;
    }
    state_lock();
    ui_prov_route_t route = route_from_state(s_phase, s_setup_pending);
    state_unlock();
    return route;
}

void ui_prov_panel_get_setup(ui_prov_setup_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        out->route = UI_PROV_ROUTE_WAIT;
        return;
    }
    state_lock();
    out->route     = route_from_state(s_phase, s_setup_pending);
    out->timed_out = (s_phase == PHASE_PROV_TIMEOUT);
    out->joining   = s_setup_pending &&
                     (s_phase == PHASE_WIFI_CONNECTING ||
                      s_phase == PHASE_WIFI_DISCONNECTED);
    out->link_down = (s_phase == PHASE_WIFI_DISCONNECTED);
    memcpy(out->qr,       s_qr,       sizeof(out->qr));
    memcpy(out->dev_name, s_dev_name, sizeof(out->dev_name));
    memcpy(out->pop,      s_pop,      sizeof(out->pop));
    memcpy(out->ssid,     s_ssid,     sizeof(out->ssid));
    state_unlock();
}

void ui_prov_panel_subscribe(ui_prov_panel_change_cb_t cb)
{
    if (!cb) return;
    // Idempotent: if already subscribed, do nothing.
    for (int i = 0; i < UI_PROV_SUBSCRIBERS_MAX; i++) {
        if (s_subs[i] == cb) return;
    }
    for (int i = 0; i < UI_PROV_SUBSCRIBERS_MAX; i++) {
        if (s_subs[i] == NULL) {
            s_subs[i] = cb;
            return;
        }
    }
    ESP_LOGW(TAG, "subscribe: no free slot (max=%d)", UI_PROV_SUBSCRIBERS_MAX);
}

void ui_prov_panel_unsubscribe(ui_prov_panel_change_cb_t cb)
{
    if (!cb) return;
    for (int i = 0; i < UI_PROV_SUBSCRIBERS_MAX; i++) {
        if (s_subs[i] == cb) {
            s_subs[i] = NULL;
            return;
        }
    }
}

void ui_prov_panel_get_status(ui_net_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        out->icon       = UI_NET_ICON_OFF;
        out->short_text = "Starting";
        out->detail_text = "Initialising";
        return;
    }

    state_lock();
    phase_t phase          = s_phase;
    bool    mqtt_up        = s_mqtt_up;
    bool    token_received = s_token_received;
    strlcpy(out->ssid, s_ssid, sizeof(out->ssid));
    strlcpy(out->ip,   s_ip,   sizeof(out->ip));
    state_unlock();

    out->provisioning = (phase == PHASE_PROVISIONING);

    switch (phase) {
    case PHASE_INIT:
        out->icon        = UI_NET_ICON_OFF;
        out->short_text  = "Starting";
        out->detail_text = "Bringing up Wi-Fi";
        break;
    case PHASE_PROVISIONING:
        out->icon        = UI_NET_ICON_OFF;
        out->short_text  = "Setup";
        out->detail_text = "Provisioning via phone app";
        break;
    case PHASE_PROV_TIMEOUT:
        out->icon        = UI_NET_ICON_OFF;
        out->short_text  = "Timed out";
        out->detail_text = "Provisioning timed out, reboot to retry";
        break;
    case PHASE_WIFI_CONNECTING:
        out->icon        = UI_NET_ICON_OFF;
        out->short_text  = "Connecting";
        out->detail_text = "Joining Wi-Fi";
        break;
    case PHASE_WIFI_DISCONNECTED:
        out->icon        = UI_NET_ICON_OFF;
        out->short_text  = "Offline";
        out->detail_text = "Wi-Fi link lost, reconnecting";
        break;
    case PHASE_WIFI_CONNECTED:
        if (!mqtt_up) {
            out->icon        = UI_NET_ICON_ALERT;
            out->short_text  = "Reconnecting";
            out->detail_text = "Cloud reconnecting...";
        } else if (!token_received) {
            out->icon        = UI_NET_ICON_ALERT;
            out->short_text  = "Sign in";
            out->detail_text = "Awaiting sign-in via phone app";
        } else {
            out->icon        = UI_NET_ICON_OK;
            out->short_text  = "Online";
            out->detail_text = "Cloud connected";
        }
        break;
    }
}

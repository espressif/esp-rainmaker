#pragma once

#include <stdbool.h>

// Provisioning / connectivity state for the controller UI.
//
// Subscribes once to APP_NETWORK_EVENT, WIFI_EVENT and IP_EVENT. Events
// update an internal cache and subscribers are notified via lv_async_call()
// so that updates from non-LVGL tasks are safe. The full-screen setup page
// (ui_show_provision) reads this cache; it is not drawn on Home.

// Register event handlers and create the internal mutex. Call once, from
// app_main, before the network task starts (so we don't miss the QR event
// if the task wins the race).
void ui_prov_panel_init(void);

// Where the boot / setup flow should be. WAIT means Wi-Fi has not reported
// yet (keep the splash). SETUP means show the dedicated QR page and stay
// there until the station has an IP. HOME means an already-provisioned
// station, or provisioning just succeeded.
typedef enum {
    UI_PROV_ROUTE_WAIT = 0,
    UI_PROV_ROUTE_SETUP,
    UI_PROV_ROUTE_HOME,
} ui_prov_route_t;

typedef struct {
    ui_prov_route_t route;
    bool            timed_out;    // BLE provisioning window closed
    bool            joining;      // credentials sent, no IP yet
    bool            link_down;    // STA disconnected while still in setup
    char            qr[256];
    char            dev_name[40];
    char            pop[20];
    char            ssid[33];
} ui_prov_setup_t;

ui_prov_route_t ui_prov_panel_route(void);
void ui_prov_panel_get_setup(ui_prov_setup_t *out);

// ---- Network status getter ---------------------------------------------
//
// Read by the status bar (Wi-Fi icon + short text) and the Settings page
// (SSID / IP / detailed status row). The struct is filled in atomically
// under the prov_panel mutex so the caller doesn't have to.

typedef enum {
    UI_NET_ICON_OFF   = 0,   // wifi_off                  — no Wi-Fi
    UI_NET_ICON_ALERT,       // android_wifi_3_bar_alert  — Wi-Fi up, cloud not OK
    UI_NET_ICON_OK,          // android_wifi_3_bar        — fully connected
} ui_net_icon_t;

typedef struct {
    ui_net_icon_t icon;
    const char   *short_text;     // "Offline" / "Connecting" / "Sign in" / "Online" / etc.
    const char   *detail_text;    // longer phrase for the Settings detail row
    bool          provisioning;   // currently in BLE-provisioning phase
    char          ssid[33];       // last SSID we saw (may be empty pre-provisioning)
    char          ip[16];         // last IP (may be empty if Wi-Fi not up)
} ui_net_status_t;

void ui_prov_panel_get_status(ui_net_status_t *out);

// Subscriber callback invoked on the LVGL task whenever an underlying
// network/cloud event flips one of the tracked flags. Multiple
// subscribers (status bar + settings page) supported; subscribe is
// idempotent and unsubscribe is symmetric.
typedef void (*ui_prov_panel_change_cb_t)(void);
void ui_prov_panel_subscribe(ui_prov_panel_change_cb_t cb);
void ui_prov_panel_unsubscribe(ui_prov_panel_change_cb_t cb);

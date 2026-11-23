# RainMaker Controller Data

Cache + worker + write-coalescing layer on top of the RainMaker User API for controller-style apps. UI-agnostic — depends on `rmaker_user_api` for the typed node model and on `rainmaker_cli_handler` for set-param round-trips, but does not pull in any UI/board headers.

## What it does

- Maintains a mutex-guarded cache of the user's nodes (`rmaker_node_t` array from `rmaker_node_model.h`).
- Single background worker task that processes:
  - **Refresh requests** — paginates `/v1/user/nodes?node_details=true&...` and rebuilds the cache.
  - **Set-param writes** — POSTs `{"<device>":{"<param>":<value>}}` to the cloud, with optimistic local cache patching for snappy UI feedback.
- **Coalesces back-to-back writes** to the same `(node, device, param)` — the in-flight value is overwritten so dragging a slider doesn't stuff up the network queue.
- Auto-wires `rmaker_user_api_auto_init` so the User-API client is ready as soon as `RMAKER_AUTH_SERVICE_EVENT_TOKEN_RECEIVED` fires, then triggers an initial refresh.

## What it does not do

- **No UI marshalling.** The change callback fires on the worker task; UI consumers (LVGL, ncurses, etc.) marshal to their own thread (`lv_async_call`, post to event loop, etc.).
- **No multi-subscriber dispatch.** Single subscriber — wrap if you need fan-out.

## Usage sketch

```c
#include "rmaker_data.h"

static void on_change(void *user_data) {
    /* Worker context — do NOT touch UI state directly. */
    lv_async_call(refresh_screen_async, NULL);
}

void app_main(void) {
    /* ... usual RainMaker bring-up: nvs_flash_init, app_network_init,
     *     esp_rmaker_node_init, esp_rmaker_auth_service_enable,
     *     esp_rmaker_start, app_network_start ... */

    rmaker_data_init();                       /* idempotent; wires auto-init */
    rmaker_data_subscribe(on_change, NULL);
    /* First refresh fires automatically when the auth token arrives. */
}

/* From a UI screen, render under the lock: */
void refresh_screen_async(void *unused) {
    rmaker_data_lock();
    size_t n = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&n);
    for (size_t i = 0; i < n; i++) {
        /* ... draw nodes[i] ... */
    }
    rmaker_data_unlock();
}

/* From a tile/slider callback, write a param: */
void on_slider_change(int32_t value) {
    char json[16];
    snprintf(json, sizeof(json), "%d", (int)value);
    rmaker_data_set_param(node_id, "Light", "Brightness", json);
}
```

## Configuration

No Kconfig options. Behaviour is fixed:
- Pending-writes queue capacity: 16.
- Pagination safety cap: 20 pages.
- Worker stack: 6144 B, priority 4.

If you need to tune any of these, edit `rmaker_data.c` or upstream a Kconfig.

## License

Apache 2.0 — see [LICENSE](LICENSE).

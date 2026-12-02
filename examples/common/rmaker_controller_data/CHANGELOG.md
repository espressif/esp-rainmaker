## v1.0.1 - 2026-12-02

### Bug Fixes

* Build on ESP-IDF v6.0: depend on `espressif/cjson` (added to the manifest) instead of the `json` component, which IDF v6.0 removed. Require `rmaker_user_api >= 1.3.1`.

## v1.0.0 - 2026-11-20

### Enhancements

* Initial version. Cache + worker + write-coalescing layer for controller-style apps:
  * Single background worker task with a coalescing pending-write queue (16-entry FIFO; repeat writes to the same `(node, device, param)` overwrite the in-flight value).
  * Optimistic local cache patching on set, reverted on failure via a forced refresh.
  * Mutex-guarded snapshot of the typed node tree (from `rmaker_node_model`); consumers iterate under `rmaker_data_lock()` / `rmaker_data_unlock()`.
  * Single-subscriber change callback fired from the worker task — UI consumers (LVGL, terminal redraws, etc.) marshal to their own thread.
  * `rmaker_data_init()` registers `rmaker_user_api_auto_init` so the User-API client is ready before the cache tries to refresh on a token event.
* No LVGL or board headers — UI-agnostic by design.
* Release resources if worker initialization fails and keep queued writes intact if replacement allocation fails.
* Requires ESP-IDF 5.1 or later, matching the RainMaker User API dependency.

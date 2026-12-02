## v1.3.1 - 2026-12-02

### Bug Fixes

* Build on ESP-IDF v6.0: cJSON comes from `espressif/cjson` instead of the `json` component, which IDF v6.0 removed.

## v1.3.0 - 2026-10-15

### Enhancements

* Helper API: `app_rmaker_user_helper_api_get_user_info()` returns user id, user name, display name, and picture URL.
* Typed node and group models (`rmaker_node_model`, `rmaker_group_model`) with paginated fetch.
* Auto-init the User API client from the RainMaker token event.
* CLI request handler built when the helper API is enabled.
* Declare the ESP RainMaker dependency required by the authentication event helpers.

### Changes

* `app_rmaker_user_helper_api_get_node_connection_status()` requests `node_details=true`. A missing or empty `node_details` array returns `ESP_OK` with `connected=false` instead of `ESP_ERR_INVALID_RESPONSE`.
* `rmaker_node_t` keeps the Local Control `POP` and `Type` from the node-list params, and an MQTT params update refreshes them. A node whose params have no Local Control service is marked so callers do not poll `user/nodes/params` for it.
* Claiming Service auth reuses the access token from `app_rmaker_user_api_login()` on the configured User API host. It no longer posts a second `login2` to `https://api.rainmaker.espressif.com`.
* Claiming Service requests use `CONFIG_RM_USER_HTTP_TX_BUFFER_SIZE` to accommodate longer access tokens.
* User API HTTP clients use a configurable 5-second network timeout by default through
  `CONFIG_RM_USER_HTTP_TIMEOUT_MS`. The RainMaker Controller S3 and Tab5 example
  configurations override it to 10 seconds for their slower controller network path.

### Bug Fix

* Return complete chunked HTTP responses up to 1 MiB. Fail incomplete responses after at most one read-timeout retry.
* Retry once on a stale reused connection. Replay GET, PUT and DELETE after a response transport failure. Replay POST only when sending the request failed.
* Retry authentication once on HTTP 401. Return the original 401 response if re-login fails.
* Serialize credential updates with requests, invoke login callbacks after unlocking, and process token events on a worker. Login and generic requests return `ESP_ERR_INVALID_STATE` before initialization.
* Reject failed node/group list requests and release partially allocated model data.
* Group and node-param helpers treat HTTP 4xx and `status=failure` as errors.

## v1.2.0 - 2026-09-08

### Enhancements

* Helper API: challenge-response mapping (`mapping/initiate`, `mapping/verify`).
* Helper API: Claiming Service `claim/initiate` and `claim/verify` in `app_rmaker_user_claim_api.c` via `esp_http_client` (does not use `app_rmaker_user_api_generic()`).

## v1.1.1 - 2026-08-19

### Changes

* Make the HTTP TX buffer size configurable with `CONFIG_RM_USER_HTTP_TX_BUFFER_SIZE`
  (2048 to 16384 bytes). Change the option to fit the request line and headers,
  including the access token in the `Authorization` header.

## v1.1.0 - 2026-07-24

### Changes

* Support HTTP session reuse on all supported ESP-IDF versions.
* Bump minimal IDF version requirement to `>=5.1`.

## v1.0.1 - 2026-06-05

### Bug Fix

* Set payload_is_json for PUT/POST calling

## v1.0.0 - 2026-02-10

### Enhancements

* Initial version, support RainMaker User API

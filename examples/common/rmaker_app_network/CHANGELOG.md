# Changelog

All notable changes to this project will be documented in this file.

## [Unreleased]

### Fixed
- The log for received Wi-Fi credentials no longer runs past a 32-character SSID, which is not NULL terminated. It used to print the Wi-Fi password that follows it in clear.

## [1.6.0]

### Added
- Transport-only builds: with `CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE` (network_provisioning with
  no Wi-Fi or Thread), `app_network_start()` brings up the BLE session with no provisioning
  endpoints, the same as `APP_NETWORK_BLE_MODE_SESSION_ONLY`. Only that BLE mode and the BLE
  transport can be selected in such a build. Use it for nodes with no IP network, such as
  Amazon Sidewalk nodes.

### Changed
- Allows `network_provisioning` 1.5.x (`^1.4.0`).

## [1.5.2]

### Fixed
- The log for received Wi-Fi credentials no longer prints the password. It shows only its first and last character, with the rest as `*`.

## [1.5.1]

### Fixed
- Wi-Fi init on hosted targets (ESP32-P4 + onboard ESP32-C6) retries `esp_wifi_init` instead of panicking when the SDIO RPC path is not ready yet.
- `app_network_init()` stores that error and `app_network_start()` returns it, instead of continuing after a failed init.

## [1.5.0]

### Added
- `CONFIG_APP_NETWORK_BLE_MODE` selects when the BLE session runs: `PROV_ONLY` (default), `ALWAYS`,
  or `SESSION_ONLY` with no network stack. The two modes that keep the session up allow BLE local
  control after provisioning.
- `app_network_provides_network()` reports if the build brings up a network stack. Pass its inverse
  as `local_only` to `esp_rmaker_node_init()`.

### Changed
- Requires `network_provisioning` 1.4.0.

## [1.3.1]

### Fixed
- POP mismatch event was getting handled even after provisioning ends, causing incorrect prints due to failures coming from local control module.

## [1.3.0]

### Added
- Exposed `app_network_get_device_pop()` API to get PoP string for a given pop_type
- Added `app_network_get_device_pop_default()` API to get PoP using cached pop_type from `app_network_start()`
- Added `app_network_get_device_service_name()` API to get the provisioning service name (BLE device name / SoftAP SSID)

### Fixed
- Fixed buffer size for service name to accommodate longer `CONFIG_APP_NETWORK_PROV_NAME_PREFIX` values

## [1.2.0]

### Fixed
- WiFi event handlers are now registered only after provisioning succeeds or when device is already provisioned,
  preventing interference with the provisioning manager's internal WiFi connection handling
- Fixed issue where `network_prov_mgr_reset_wifi_sm_state_on_failure()` could fail due to WiFi being in connecting state
- Removed retry logic when `CONFIG_APP_NETWORK_RESET_PROV_ON_FAILURE` is not set, allowing re-provisioning from phone app after failure

## [1.1.0]

### Added
- Asynchronous network connection support using CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION
- User authentication device type
- AI agent device subtype

## [1.0.0]

### Added
- First version of the RainMaker App Network component on idf registry
- WiFi management and configuration functionality
- Thread network connectivity support
- Unified API for different network protocols
- Seamless ESP RainMaker framework integration

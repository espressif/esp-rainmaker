# ESP RainMaker Controller

This example turns an ESP device into an **ESP RainMaker controller**. The same application APIs serve two boards:

| Board | Front-end | Target |
|-------|-----------|--------|
| ESP32-S3 (also ESP32 / C3 / C6 / …) | UART CLI, no UI | `esp32s3` and the other non-P4 targets in the component rules |
| M5Stack Tab5 | Touchscreen UI | `esp32p4` (Wi-Fi / BLE on the onboard C6) |

Both can list and control the user's other RainMaker nodes. Parameter reads and writes try the LAN first and fall back to the cloud. Both can BLE-provision another RainMaker device.

## Features

- **Controller node**: Registers as an ESP RainMaker controller with the cloud.
- **User API**: Node listing, params, config, schedules, and node removal (`CONFIG_ENABLE_RM_USER_HELPER_API`). The refresh token comes from the RainMaker Auth Service.
- **Standard RainMaker features**: Wi-Fi provisioning of *this* controller, OTA, timezone, scheduling, scenes, system service, and optional ESP Insights.
- **Seamless local control**: `getparams` / `setparams` / `getnodeconfig` (and schedule commands that reuse them) try LAN HTTP via [esp_local_controller](https://components.espressif.com/components/espressif/esp_local_controller) and [protocomm_ext](https://components.espressif.com/components/espressif/protocomm_ext) when the peer is on the same network (`_esp_local_ctrl._tcp` mDNS). If the node is not found or the local session fails, the same call uses the RainMaker User API. There is no separate local-vs-cloud command.
- **BLE provision other devices**: Assisted-Claim, bind (CR or MQTT by peer capability), and send Wi-Fi credentials over NimBLE central ([network_provisioner](https://components.espressif.com/components/espressif/network_provisioner)). The S3 image does this from the `provision` CLI. The Tab5 image does it from the Settings screen. Both call `app_provision_run()`.

## Source layout

| Directory | Role | Public entry |
|-----------|------|----------------|
| `main/cli/` | UART console (`CONFIG_EXAMPLE_RM_CLI_ENABLE`) | `app_cli_init()`, `app_cli_provision_register()` |
| `main/node_ctrl/` | Node get/set: prefer LAN `local_ctrl`, else cloud User API | `app_node_ctrl_*.h`, `app_user_api_ensure_ready()` |
| `main/local_ctrl/` | LAN mDNS + HTTP esp_local_ctrl transport | `app_local_ctrl.h` |
| `main/provision/` | BLE provision orchestration | `app_provision.h` + `provision_host.h` |
| `main/ui/` | Tab5 LVGL screens (`CONFIG_EXAMPLE_RM_UI_ENABLE`, ESP32-P4 only) | `ui.h` |

A provision front-end registers an `app_provision_host_t` (console or the Tab5 UI), fills `app_provision_params_t`, then calls `app_provision_run()`. A UI caller supplies `is_cancelled` in the params so the worker can stop between provisioning phases. Do not drive session/claim/bind modules from the UI or CLI directly.

## Configuration

Run `idf.py menuconfig` and open **Example Configuration**:

| Option | Description |
|--------|-------------|
| **Boot Button GPIO** | GPIO number for the Boot button (used for reset). |
| **Proof of Possession Type** | `0` = MAC, `1` = Random, `2` = None. |
| **Example README URL** | Optional URL to show in node config (e.g. this README). |
| **Enable M5Tab5 touchscreen UI** | ESP32-P4 only. Default on for `esp32p4`. Requires `M5TAB5_PATH`. |
| **Enable UART CLI** | UART REPL (`getnodes`, `provision`, ...). On for both boards by default. Turn it off for a UI-only Tab5 image. |
| **Prefer LAN local control** | When enabled (default), param/config try mDNS + HTTP local control first. |
| **Skip mDNS after a miss** | Seconds to skip mDNS after a node is not found on LAN (default 60; 0 = query every time). |
| **Enable BLE provision** | Build BLE provision of *other* RainMaker devices. The UART `provision` command also needs the UART CLI. |

Other RainMaker and transport options (Wi-Fi/Thread, BLE provisioning of this controller, etc.) are in their respective menus.

## ESP32-S3 (no UI)

UART console only. There is no display code in this build: `CONFIG_EXAMPLE_RM_UI_ENABLE` depends on ESP32-P4.

### Hardware

- An ESP32 series board (for example ESP32-S3, ESP32, ESP32-C3, ESP32-C6).
- A **Boot** button for Wi-Fi reset and factory reset (GPIO configurable in menuconfig).
- USB-UART for the console and flashing.

### Build and flash

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p <PORT> flash monitor
```

`esp32`, `esp32c3`, `esp32c6`, and the other chips in the component rules use the same commands. ESP32-S2 and ESP32-H2 are not in the `protocomm_ext` target list, so local control and BLE provision of peers are not built there. An ESP32-P4 build is the M5Stack Tab5: set `M5TAB5_PATH` to M5Tab5-UserDemo. A plain ESP32-P4 board is not a target of this example.

After flashing, connect over UART. The console prompt is:

```text
rainmaker_controller_cli>
```

Use the phone app to provision *this* controller (same as other RainMaker nodes). Once it is connected, the CLI commands below are available. The first User API command initializes the RainMaker API with the controller's refresh token and base URL.

### CLI commands

| Command | Description |
|---------|-------------|
| `getnodes` | List all node IDs associated with the user. |
| `getnodedetails` | Get detailed info for all nodes (config, status, params). |
| `getparams <node_id>` | Get parameters of the given node. |
| `setparams <node_id> <json_payload>` | Set parameters. Quote JSON as shown below. |
| `getnodeconfig <node_id>` | Get node configuration. |
| `getnodestatus <node_id>` | Get online/offline status of the node. |
| `getschedules <node_id>` | Get schedule information for the node. |
| `setschedule <node_id> <json_payload>` | Set schedule for the node. |
| `removenode <node_id>` | Remove user–node mapping. |
| `getheapstatus` | Print free and minimum free heap size. |
| `provision --scan [--prefix PROV_] [--timeout_ms 5000]` | List nearby provisioning peers without connecting. |
| `provision --qrcode <json>` | BLE-provision using a phone-app QR payload (`name` + optional `username`/`pop`). `transport` must be `ble`. |
| `provision --qrcode -` | Same, but paste the QR JSON on the next line. |
| `provision [--prefix PROV_] [--addr AA:BB:...] [--timeout_ms 10000] [--pop POP]` | BLE-provision by scan prefix (prompts for PoP/username if needed). |
| `help` | List registered commands. |

UART provisioning runs synchronously. On Tab5, cancelling a prompt or leaving the
Add Device page asks the provisioning worker to stop after the current operation
and release the BLE session.

**Example**

```text
rainmaker_controller_cli> getnodes
1. <node_id_1>
2. <node_id_2>

rainmaker_controller_cli> getnodestatus <node_id_1>
Node <node_id_1> is online

rainmaker_controller_cli> setparams <node_id_1> "{\"Light\":{\"Power\":true}}"
```

### Provision another device from the CLI

The controller must already be provisioned and logged in (User Auth refresh token). Put the target device into BLE provisioning mode, then:

```text
rainmaker_controller_cli> provision --qrcode "{\"ver\":\"v1\",\"name\":\"PROV_01e72c\",\"username\":\"wifiprov\",\"pop\":\"f5f69fe3\",\"transport\":\"ble\"}"
```

Wrap inline JSON in double quotes and escape each quote within it with a backslash. `provision --qrcode -` accepts raw QR JSON on the next line. The command requires `"transport":"ble"`.

Without `--qrcode`:

```text
rainmaker_controller_cli> provision --prefix PROV_
```

Follow the prompts: pick peer → PoP / username if the peer requires them. The bind and claim rules are in [BLE provision of a peer](#ble-provision-of-a-peer) below.

## M5Stack Tab5 (UI)

Touchscreen controller. The UART CLI is still compiled by default (`CONFIG_EXAMPLE_RM_CLI_ENABLE`) so the same console commands work on the P4 USB-Serial/JTAG port. Set that option to `n` for a UI-only image. The UI does not go through the CLI; it calls `app_node_ctrl_*` and `app_provision_run()`.

### Hardware

| Part | Detail |
|------|--------|
| Board | M5Stack Tab5. Application CPU is ESP32-P4 rev v1.3. Logical canvas **1280×720** landscape. |
| Wi-Fi / BLE | Onboard ESP32-C6 over esp-hosted SDIO. Pin **esp-hosted 2.12.11**. The C6 speaks the v2 RPC; hosted 3.x times out. |
| Display | MIPI DSI, GT911 touch, RGB565. The panel is rotated 90° or 270°. |
| Battery | NP-F550 2S pack. Fuel gauge is an INA226 at I2C `0x41` (5 mΩ shunt). Charging is the sign of the current, not the charger status pin. |
| Flash | 16 MB. Partition table `partitions_tab5.csv`. The app partition is 6 MB. Factory NVS is at `0x056000`. |
| Console / flash | ESP32-P4 USB-Serial/JTAG. Do not use the C6 UART for this firmware. |

### Build and flash

1. Clone [M5Tab5-UserDemo](https://github.com/m5stack/M5Tab5-UserDemo) and export its path. CI pins commit `68b19d37fbf9cefd5f256992f5dca34794c62ab4`.
2. The manifest pins **LVGL 9.2** and **esp_lvgl_port 2.7.1**. This port uses the P4 PPA for display rotation.
3. Build:

```bash
export M5TAB5_PATH=/path/to/M5Tab5-UserDemo
idf.py set-target esp32p4
idf.py build
idf.py -p <PORT> flash monitor
```

`sdkconfig.defaults.esp32p4` carries hosted SDIO pinout, NimBLE-in-PSRAM, FatFs, and the 16 MB `partitions_tab5.csv` layout. Factory NVS is at **0x056000** (`rainmaker.py claim --fctry-offset 0x056000` if you claim on the host). Current Tab5 boards ship **ESP32-P4 rev v1.x** (the unit used here is v1.3). The defaults select `CONFIG_ESP32P4_SELECTS_REV_LESS_V3`, which does not boot a v3.x / ECO5 chip. For a later revision, turn that option off in menuconfig and rebuild.

`espressif/esp_hosted` is pinned to **2.12.11** so the host speaks the same v2 RPC protocol as the factory C6 image. A C6 moved to 2.12.12 over RainMaker OTA stays on that protocol and is the image this host is meant to talk to. A 3.x C6 image enumerates SDIO and then times out every Wi-Fi RPC. This example does not flash the C6; update that firmware separately and keep it on the 2.12 line.

**Known Tab5 issue:** after Wi-Fi reset the GT911 touch controller can stop reporting until a **hard power cycle** (unplug / hold power). A soft reboot is not enough. The same applies after some hosted C6 recoveries.

### Screens

Chrome is English (Montserrat). Device, room, group, schedule, and scene names use `ui_font_name_32`, which also covers the Chinese glyphs those names need.

| Screen | What it does |
|--------|----------------|
| Home | Four tiles: Scenes, Devices, Schedules, Control. A QR code is shown until this controller is provisioned. |
| Scenes | Activate a scene. New scenes pick an icon (for example a walking figure for "away"). |
| Devices | Cards grouped by room. Rename a device, or move it to another room. |
| Schedules | Create, edit, delete, and enable or disable. One cloud id can cover several nodes. If those nodes do not all turn on or all turn off, the row names each device with its own verb (`Turn on Light1 · Turn off Light`). Brightness or hue with no Power still counts as turn on. |
| Control | Lights in the current room: scene, power, brightness, colour. |
| Settings | Account, internal and external RAM, battery, firmware, node id, backlight, rotation, timezone, BLE add-device, Wi-Fi reset, factory reset. |

The status bar shows battery percent. A bolt is drawn only while the pack current says the tablet is charging.

### Flow

```text
boot → splash
        ├─ not provisioned → Home shows a QR code; the phone app provisions this controller
        └─ provisioned → prefetch homes, nodes, and schedules once
                         MQTT updates params and schedules after that
                         opening a page does not fetch again
```

- Reload, move-to-room, and schedule save / delete / enable show a spinner until the request returns. Light toggles and sliders update immediately.
- Adding another RainMaker device uses BLE. The controller reuses its current Wi-Fi, then claims and binds the peer. The UI runs `app_provision_run()` on a worker and supplies a cancellation callback checked between provisioning phases.
- Parameter reads and writes for one node try LAN local control first (`_esp_local_ctrl._tcp`). If the node is not on the LAN, the same call uses the User API. Scene activation and group writes send one multi-node payload and stay on the cloud, including while the uplink is down.

### Technical notes

- `bsp_display_lock()` is recursive. Do not delete the widget that was just clicked inside its event callback. Change screens with `lv_async_call`.
- Homes, nodes, and params are cached in `rmaker_controller_data`. The UI reads that cache. Writes go through the cache worker and then `app_node_ctrl_*`.
- A LAN write does not take the cloud User-API lock. Each device has its own session lock, so one node's POP lookup or mDNS does not stall another's already-open HTTP session.
- Schedule fetch and schedule enable/disable share one permanent worker. Schedule save and delete use a second worker. The provision worker is a third. All three stacks are in PSRAM (`xTaskCreatePinnedToCoreWithCaps`) because a 20 KB internal stack failed to allocate once the heap was fragmented. They stay safe because `sdkconfig.defaults.esp32p4` sets `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`, so flash/NVS writes take a mutex and do not suspend the cache under a PSRAM stack (`SPI_FLASH_CACHE_NO_DISABLE`). Turning XIP off with `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY` still set will panic on the first schedule NVS write. The work is TLS, `esp_wifi_remote` and NVS through the IDF drivers.
- The first UART/`screenshot` capture creates a 10 KB internal-RAM worker that stays allocated for the life of the process (developer feature). Recreate-on-demand was skipped to keep the capture path simple.
- A schedule write is `{"Schedule":{"Schedules":[...]}}`. Enable and disable send `operation` `enable` or `disable` with the id only. An `edit` that sets `enabled` does not change the switch. The service forces `enabled: true` on `add`.

## BLE provision of a peer

Used by the S3 `provision` CLI and by the Tab5 add-device screen.

QR fields choose *credentials*; the peer `proto-ver` security version still decides the handshake:

- no `pop` → Sec0, or Sec1 with `no_pop`
- `pop` only → Sec1 PoP (peer must be Sec1; Sec2 is rejected because there is no username)
- `username` + `pop` → Sec2; if the peer is Sec1 the pop is reused as PoP and username is ignored

Then: (Assisted Claiming if advertised) → reuse the controller's current Wi-Fi (Enter on the CLI, or the current network on Tab5) or type `n` on the CLI to scan and pick an SSID → bind → apply Wi-Fi → for MQTT mapping, poll `user/nodes/mapping` until confirmed.

Binding is chosen from peer `proto-ver` capabilities (no prefer/fallback):

- `rmaker_extra.cap` contains `ch_resp` → BLE `ch_resp` + User API `mapping/initiate` + `mapping/verify`
- otherwise → BLE `cloud_user_assoc` + User API `user/nodes/mapping`
- peer has no `cloud_user_assoc` (e.g. `CONFIG_ESP_RMAKER_DISABLE_USER_MAPPING_PROV`) → skip bind, still send Wi-Fi credentials

Assisted Claiming and challenge-response bind compile their protobufs into this example when the controller firmware itself does not enable `CONFIG_ESP_RMAKER_ASSISTED_CLAIM` or `CONFIG_ESP_RMAKER_ENABLE_CHALLENGE_RESPONSE`. The Claiming Service host is `CONFIG_RM_USER_CLAIM_SERVICE_BASE_URL` only.

SoftAP provisioning of peers is not supported.

## Notes

- **User API**: Depends on `CONFIG_ENABLE_RM_USER_HELPER_API=y` (set in `sdkconfig.defaults` for this example).
- **BLE provision peers**: `CONFIG_EXAMPLE_RM_PROVISION_ENABLE` selects NimBLE central/observer and `CONFIG_NETWORK_PROV_KEEP_BLE_ON_AFTER_PROV`. IDF defaults the two roles on, so `sdkconfig.defaults` sets `CONFIG_BT_NIMBLE_ROLE_CENTRAL=n` and `CONFIG_BT_NIMBLE_ROLE_OBSERVER=n`. Enabling provision selects them again. The Tab5 defaults turn provision on. Pulls `espressif/network_provisioner` on supported targets.
- **Local control**: Pulled from the ESP Component Registry (`espressif/esp_local_controller` ^1.1.0, `espressif/protocomm_ext` ^1.1.0, `espressif/network_provisioner` ^2.0.1 in `main/idf_component.yml`; IDF >= 5.3) on esp32, esp32s3, esp32c2/c3/c5/c6/c61, and esp32p4. Commands look up the node id as the `_esp_local_ctrl._tcp` SRV instance (IPv4 only) and use HTTP local control; on failure they fall back to the RainMaker User API. Only **legacy** RainMaker devices (`esp_local_ctrl` properties `config`/`params`) are supported — not neo-firmware `_esp_rmaker_ctrl`. The peer must have Local Control enabled (e.g. `CONFIG_ESP_RMAKER_LOCAL_CTRL_AUTO_ENABLE`). Logs show `via local` vs `via cloud`. When cloud Type is known, a peer that advertises a lower `sec_ver` is refused.
- **First LAN command needs the cloud**: POP and security Type are read from cloud node **params** (`Local Control.POP` / `Type`), not from config. Until that lookup succeeds, Sec1/Sec2 sessions cannot be established even if the peer is on the LAN. In the UI build, POP and Type come from the node-list and MQTT cache with no extra params GET, and a node with no Local Control service is skipped until the next list refresh or an MQTT update. CLI builds have no node cache: a params response with no Local Control block is remembered for `CONFIG_EXAMPLE_RM_LOCAL_CTRL_NO_CREDS_TTL_S` (default 300 s), not the mDNS-miss TTL. Cache is RAM-only (lost on reboot); there is no NVS copy of POP.
- **Local session cache**: After the first cloud POP lookup, later commands reuse POP/Type from RAM. Up to `CONFIG_EXAMPLE_RM_LOCAL_CTRL_MAX_SESSIONS` HTTP sessions stay open, one per device. When all slots are occupied, requests for another node use the cloud. A background warm task opens a session for an online node that does not have one yet, closes sessions idle for 3 minutes (`app_local_ctrl_close_idle()`), and parks that node so the periodic pass does not reopen it until a user action or the Devices page asks. The first tap after an idle close pays the proto-ver handshake again unless the Devices page is open. A failed local command retries the handshake once before the cloud fallback. While a device's session is up, `getparams`/`setparams`/`getnodeconfig` for that node skip mDNS, cloud, and handshake, and `setparams` sends one property write. The UI warm task keeps the last PTR browse (up to 16 hits) for peers whose instance name is not the node id. It refreshes about once a minute, or on the next pass after an SRV miss, and does not clear the previous hits while the query is in flight. The user set path only reads that cache. A CLI build has no warm task, so an SRV miss runs the same browse inline. A miss before the first successful browse does not start the mDNS cooldown. After that, a node mDNS does not find is skipped for `CONFIG_EXAMPLE_RM_LOCAL_CTRL_MDNS_MISS_TTL_S` seconds. The cred table holds 8 nodes. A miss timestamp does not evict a stored POP.
- **4 MB layout**: Local control and BLE provision together use most of the app partition on `partitions_4mb_optimised.csv`. Leave `EXAMPLE_RM_LOCAL_CTRL_ENABLE` and `EXAMPLE_RM_PROVISION_ENABLE` off on targets that do not need them. The Tab5 build uses a 6 MB app partition; the current ESP32-P4 image leaves about 8% of that partition free. That headroom is accepted for this MR. The welcome frame stays a raw 1280x720 RGB565, and `ui_font_name_32` stays in the app image: device and room names are arbitrary CJK, so the font cannot be cut down to a fixed string list, and a JPEG welcome frame needs a check on the panel. Both are a follow-up.
- **Partition table**: The S3 example uses a custom 4 MB partition table; ensure `rainmaker.py claim` uses the correct factory partition address if you use it. Tab5 factory NVS is at `0x056000`.
- **Reset**: Long-press Boot button for Wi-Fi reset (3 s) or factory reset (10 s), as configured in the app driver. Tab5 also exposes Wi-Fi reset and factory reset on the Settings screen.
- **Local control follow-ups**: Restore cached credentials after an offline reboot, fan out scene and group writes over the LAN, and make cloud/local routing priority configurable. Peer provisioning still infers UUIDs from the RainMaker endpoint registration order. Name-based lookup requires descriptor support in the BLE provisioner.

## Related Documentation

- [ESP RainMaker](https://rainmaker.espressif.com/)
- [Time service](https://rainmaker.espressif.com/docs/time-service.html)
- [esp_local_controller](https://components.espressif.com/components/espressif/esp_local_controller)
- [protocomm_ext](https://components.espressif.com/components/espressif/protocomm_ext)

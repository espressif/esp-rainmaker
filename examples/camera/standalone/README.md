# RainMaker Camera

This example demonstrates how to build a smart camera using ESP chipsets with AWS Kinesis Video Streams (KVS) WebRTC SDK integration and ESP RainMaker for device management.

 - The purpose of this example is to showcase the Real-time video streaming over WebRTC with the help of the device management via ESP RainMaker

## Prerequisites

- IDF version: v5.5.x. For ESP32-P4 boards use the v5.5.5 tag (see the note below the board table).
- ESP32-P4, ESP-S3, or other ESP32 variants
    - We recommend using ESP32-P4 or ESP-S3 as they have better camera support and hence live streaming is possible
    - For other chipsets, file based streaming is provided
- Tested on the following Dev boards:
    1. [ESP32-P4-Function Ev Board](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32p4/esp32-p4-function-ev-board/user_guide.html)
    2. [ESP-S3-EYE](https://github.com/espressif/esp-who/blob/master/docs/en/get-started/ESP32-S3-EYE_Getting_Started_Guide.md)
- Amazon Kinesis Video Streams WebRTC SDK C repository: Please clone https://github.com/espressif/esp-port-for-amazon-kvs-sdk
- ESP RainMaker App (iOS/Android) with KVS streaming

## Setup ESP-IDF

Please follow the [official guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32p4/) to install and setup the IDF environment:

Main steps involved form Mac/Linux after downloading/cloning the SDK are

```bash
   ./install.sh # Installs the essential tools
   . $IDF_PATH/export.sh # Sets up the environment
```
More comprehensive documentation for setup:
 - [MacOS/Linux](https://docs.espressif.com/projects/esp-idf/en/latest/esp32p4/get-started/linux-macos-setup.html)
 - [Windows](https://docs.espressif.com/projects/esp-idf/en/latest/esp32p4/get-started/windows-setup.html)

## Claiming the Device
 - The firmware supports self-claiming and assisted claiming for seamless experience. So no additional configuration is required while using with public RainMaker.
 - For host-driven claiming OR for production use-case, please follow camera options in `esp-rainmaker-cli` and `esp-rainmaker-admin-cli` respectively.

## BUILD

- Set up the KVS_SDK_PATH environment variable with clone of the Amazon KVS WebRTC SDK from [here](https://github.com/espressif/esp-port-for-amazon-kvs-sdk) with `--recursive` option:

```bash
    git clone --recursive git@github.com:espressif/esp-port-for-amazon-kvs-sdk.git esp-port-for-amazon-kvs-sdk
    export KVS_SDK_PATH=/path/to/esp-port-for-amazon-kvs-sdk
```

*__NOTE__*:
  1. Confirm that you cloned the default branch
  2. If you missed the `--recursive` option during cloning, run `git submodule update --init --recursive`

Go to the example directory and follow the steps below:
```bash
    cd esp-rainmaker/examples/camera/standalone
    idf.py set-target [esp32p4/esp32s3/esp32]
```

### Board-specific builds (ESP32-P4)

The P4 build ships per-board overlays that layer on top of `sdkconfig.defaults`
+ `sdkconfig.defaults.esp32p4`. Pass the overlay chain in the **same**
`set-target` invocation — otherwise the board's choice symbols lose to the
already-generated `sdkconfig`:

| Board | Overlay | Co-processor |
|-------|---------|--------------|
| ESP32-P4-EYE (pre-v3 silicon) | `sdkconfig.defaults.p4_eye.esp32p4` | on-board C6, flashed in-system |
| ESP32-P4-EYE (v3+ / P4X) | `sdkconfig.defaults.p4x_eye.esp32p4` | on-board C6, flashed in-system |
| ESP32-P4-Function-EV v1.2 | `sdkconfig.defaults.p4_function_ev_board_v12.esp32p4` | external C6 (ESP-Prog) |
| ESP32-P4-Function-EV v1.6 | `sdkconfig.defaults.p4_function_ev_board_v16.esp32p4` | external C6 (ESP-Prog) |
| ESP32-P4 + C5 core board | `sdkconfig.defaults.p4_c5_core_board.esp32p4` | on-board C5, flashed in-system |

**ESP32-P4-EYE or ESP32-P4X-EYE?** Launchpad lists both images under ESP32-P4. They
differ in the P4 silicon revision they boot on:

- `p4_eye`: revisions before v3 (v1.x and earlier).
- `p4x_eye`: revision v3.1 and later.

The revision is in the chip line esptool prints when it connects, and that Launchpad
shows in its console: `Chip type: ESP32-P4 (revision v3.1)` (esptool v5) or
`Chip is ESP32-P4 (revision v3.1)` (v4). `esptool.py chip_id` prints it too.

The wrong image does no harm. The bootloader stops with
`chip revision check failed. Required >= v3.1, found v1.3.` (or `Required <= ...`).
Flash the other one.

**ESP32-P4 boards: build with ESP-IDF v5.5.5.** Later v5.5 releases, including v5.5.6
and `release/v5.5`, and every v6.x release so far reject the RAW input of these
sensors in the CSI driver. The node then builds and provisions but streams no video.
Use the v5.5.5 tag until a release has the CSI driver fix.

```bash
    # e.g. ESP32-P4-EYE
    idf.py -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.esp32p4;sdkconfig.defaults.p4_eye.esp32p4' set-target esp32p4 build
```

On the `p4_eye` / `p4x_eye` / `p4_c5_core_board` boards the on-board
co-processor is flashed automatically from the P4 image via `slave_flasher`.
Drop the C6/C5 `network_adapter` binaries into `target-firmware/` first — see
`target-firmware/README.md`. The Function-EV boards flash their external C6
directly over ESP-Prog (see below).

- Different Development boards have different options for CONSOLE and LOGs
- You may want to do menuconfig and change it as per your board

```bash
    idf.py menuconfig
    # Go to Component config -> ESP System Settings -> Channel for console output
    # (X) USB Serial/JTAG Controller # For ESP32-P4 Function_EV_Board V1.2 OR V1.5
    # (X) Default: UART0 # For ESP32-P4 Function_EV_Board V1.4
```
- If the console selection is wrong, you will only see the initial bootloader logs. Please change the console as instructed above and reflash the app to see the complete logs.


- Build and flash the example
```bash
    idf.py build
    idf.py -p [PORT] flash monitor
```

*__NOTE__*:
- While using P4+C6 setup, please build and flash the network_adapter example from `${KVS_SDK_PATH}/examples/network_adapter` on ESP32-C6.
- ESP32-C6 does not have an onboard UART port. You will need to use [ESP-Prog](https://docs.espressif.com/projects/esp-iot-solution/en/latest/hw-reference/ESP-Prog_guide.html) board or any other JTAG.
- Use following Pin Connections:

| ESP32-C6 (J2/Prog-C6) | ESP-Prog |
|----------|----------|
| IO0      | IO9      |
| TX0      | TXD0     |
| RX0      | RXD0     |
| EN       | EN       |
| GND      | GND      |

```bash
    cd ${KVS_SDK_PATH}/examples/network_adapter
    idf.py set-target esp32c6
    idf.py build
    idf.py -p [ESP32-C6-PORT] flash monitor
```

## Device Configuration

After flashing the firmware, configure the device:

1. Use the ESP RainMaker phone app to provision Wi-Fi credentials. The step also involves associating the user with the device
2. Once done, thhe camera device should show up in the RainMaker app
3. You can start streaming from the device details page to view the camera feed.

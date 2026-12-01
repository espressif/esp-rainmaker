# RainMaker controller example main component
#
# Layout:
#   cli/         UART console front-end (CONFIG_EXAMPLE_RM_CLI_ENABLE)
#   node_ctrl/   Node get/set API (LAN preferred, cloud fallback)
#   local_ctrl/  LAN esp_local_ctrl transport
#   provision/   BLE provision application API
#   ui/          M5Tab5 LVGL UI (CONFIG_EXAMPLE_RM_UI_ENABLE)
#   tab5_board/  board_init (folder name avoids colliding with the BSP)

set(srcs
    app_driver.c
    app_main.c
    node_ctrl/app_node_ctrl.c
    node_ctrl/app_user_api_ready.c
)

set(inc_dirs
    "."
    "cli"
    "node_ctrl"
    "local_ctrl"
    "provision"
)

if(CONFIG_EXAMPLE_RM_CLI_ENABLE)
    list(APPEND srcs cli/app_cli.c)
endif()

if(CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE)
    list(APPEND srcs local_ctrl/app_local_ctrl.c)
endif()

if(CONFIG_EXAMPLE_RM_PROVISION_ENABLE)
    list(APPEND srcs
        provision/app_provision.c
        provision/provision_host.c
        provision/provision_session.c
        provision/provision_wifi.c
        provision/provision_claim.c
        provision/provision_bind.c
    )
    if(CONFIG_EXAMPLE_RM_CLI_ENABLE)
        list(APPEND srcs
            cli/cli_provision.c
            provision/provision_host_console.c
        )
    endif()
endif()

set(embed_files)
set(req_list
    rmaker_user_api
    rmaker_controller_data
)
set(priv_req
    bt
    nvs_flash
    esp_wifi
    esp_rainmaker
    protobuf-c
    rmaker_app_network
    console
    json
    mdns
    esp_http_client
)

if(CONFIG_EXAMPLE_RM_UI_ENABLE)
    list(APPEND srcs
        user_profile.c
        audio_chime.c
        tab5_board/board_init.c
        assets/rainmaker_logo_vertical.c
        assets/rainmaker_logo_horizontal.c
        assets/ui_font_name_32.c
        ui/theme.c
        ui/ui_nav.c
        ui/status_bar.c
        ui/battery.c
        ui/screen_splash.c
        ui/screen_home.c
        ui/screen_provision.c
        ui/prov_panel.c
        ui/display_rotation.c
        ui/app_brightness.c
        ui/screen_settings.c
        ui/screen_manage.c
        ui/tile_size.c
        ui/screen_idle.c
        ui/screen_welcome.c
        ui/ui_prefetch.c
        ui/group_params.c
        ui/group_bar.c
        ui/scene_style.c
        ui/device_style.c
        ui/screen_scenes.c
        ui/screen_control.c
        ui/screen_devices.c
        ui/screen_device_detail.c
        ui/screen_scene_detail.c
        ui/screenshot.c
        ui/screen_schedules.c
        ui/screen_schedule_detail.c
        ui/provision_host_ui.c
    )
    if(CONFIG_EXAMPLE_RM_UI_MATERIAL_ICONS)
        list(APPEND srcs
            assets/material_symbols_32.c
            assets/material_symbols_64.c
        )
    endif()
    list(APPEND inc_dirs "ui" "assets" "tab5_board")
    list(APPEND embed_files "assets/audio/startup_sfx.mp3")
    set(welcome_image "${CMAKE_CURRENT_SOURCE_DIR}/assets/welcome_home.rgb565")
    set(welcome_source "${CMAKE_CURRENT_BINARY_DIR}/welcome_home.S")
    configure_file("assets/welcome_home.S.in" "${welcome_source}" @ONLY)
    set_source_files_properties("${welcome_source}" PROPERTIES OBJECT_DEPENDS "${welcome_image}")
    list(APPEND srcs "${welcome_source}")
endif()

# REQUIRES must be declared on the IDF requirements-generation pass,
# which does not yet have CONFIG_EXAMPLE_RM_UI_ENABLE. Gate on target
# instead so P4 builds actually link the BSP / LVGL / FatFs / OTA deps.
if(IDF_TARGET STREQUAL "esp32p4" OR "$ENV{IDF_TARGET}" STREQUAL "esp32p4")
    list(APPEND req_list m5stack_tab5 lvgl esp_lcd_touch app_update)
    list(APPEND priv_req
        fatfs
        esp_app_format
        app_update
        chmorgan__esp-audio-player
        esp_hosted
        esp_driver_jpeg
        esp_mm
        esp_timer
        hal
        esp_lcd_touch
    )
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS ${inc_dirs}
                       EMBED_FILES ${embed_files}
                       REQUIRES ${req_list}
                       PRIV_REQUIRES ${priv_req})

if(CONFIG_EXAMPLE_RM_UI_ENABLE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LV_LVGL_H_INCLUDE_SIMPLE)
    # BSP CMakeLists lists INCLUDE_DIRS twice; keep the include/ root so
    # `#include <bsp/m5stack_tab5.h>` resolves even if only include/bsp is public.
    if(DEFINED ENV{M5TAB5_PATH})
        target_include_directories(${COMPONENT_LIB} PRIVATE
            "$ENV{M5TAB5_PATH}/platforms/tab5/components/m5stack_tab5/include")
    endif()
endif()

if(CONFIG_EXAMPLE_RM_PROVISION_ENABLE)
    # Reuse claim / chal_resp / user_mapping protobuf-c generated files from
    # esp_rainmaker. Resolve the component directory by folder name so this
    # works with override_path (esp_rainmaker) and Component Manager
    # (managed_components/espressif__esp_rainmaker).
    set(rmaker_dir "")
    idf_build_get_property(component_dirs BUILD_COMPONENT_DIRS)
    foreach(dir IN LISTS component_dirs)
        get_filename_component(base "${dir}" NAME)
        if(base STREQUAL "esp_rainmaker" OR base STREQUAL "espressif__esp_rainmaker")
            set(rmaker_dir "${dir}")
            break()
        endif()
    endforeach()
    if(NOT rmaker_dir)
        message(FATAL_ERROR "esp_rainmaker component not found; cannot include protobuf-c headers")
    endif()
    target_include_directories(${COMPONENT_LIB} PRIVATE "${rmaker_dir}/src/core")
    # esp_rainmaker only compiles these pb-c files when the controller itself
    # is an assisted-claim or challenge-response node. A self-claim controller
    # still has to speak those protobufs to provision a peer.
    if(NOT CONFIG_ESP_RMAKER_ASSISTED_CLAIM)
        target_sources(${COMPONENT_LIB} PRIVATE "${rmaker_dir}/src/core/esp_rmaker_claim.pb-c.c")
    endif()
    if(NOT CONFIG_ESP_RMAKER_ENABLE_CHALLENGE_RESPONSE)
        target_sources(${COMPONENT_LIB} PRIVATE "${rmaker_dir}/src/core/esp_rmaker_chal_resp.pb-c.c")
    endif()
endif()

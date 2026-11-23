# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

if(DEFINED ENV{RMAKER_PATH})
  set(RMAKER_PATH $ENV{RMAKER_PATH})
else()
  set(RMAKER_PATH ${CMAKE_CURRENT_LIST_DIR}/../..)
endif(DEFINED ENV{RMAKER_PATH})

# Tab5 BSP (ESP32-P4). Required when building the touchscreen UI.
if(DEFINED ENV{IDF_TARGET} AND "$ENV{IDF_TARGET}" STREQUAL "esp32p4")
    if(NOT DEFINED ENV{M5TAB5_PATH})
        message(FATAL_ERROR
            "ESP32-P4 / M5Tab5 build requires M5TAB5_PATH, e.g.\n"
            "  export M5TAB5_PATH=$PWD/M5Tab5-UserDemo\n"
            "Repo: https://github.com/m5stack/M5Tab5-UserDemo")
    endif()
    set(EXTRA_COMPONENT_DIRS
        "$ENV{M5TAB5_PATH}/platforms/tab5/components/m5stack_tab5"
        "$ENV{M5TAB5_PATH}/platforms/tab5/components/esp_lcd_st7121")
elseif(DEFINED ENV{M5TAB5_PATH})
    set(EXTRA_COMPONENT_DIRS
        "$ENV{M5TAB5_PATH}/platforms/tab5/components/m5stack_tab5"
        "$ENV{M5TAB5_PATH}/platforms/tab5/components/esp_lcd_st7121")
endif()

set(PROJECT_VER "1.2")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(rainmaker_controller)

# Temporary workaround for network_provisioning + KEEP_BLE_ON_AFTER_PROV:
# scheme_ble.c declares unused `esp_err_t err` in
# network_prov_scheme_ble_event_cb_free_ble() when
# CONFIG_NETWORK_PROV_KEEP_BLE_ON_AFTER_PROV=y (upstream component bug).
# CI uses EXTRA_CFLAGS=-Werror=unused-variable; set per-file flags in the
# component's directory scope so they apply to that translation unit.
# The one-line fix is in espressif/network_provisioning scheme_ble.c
# (unused `esp_err_t err` under KEEP_BLE_ON_AFTER_PROV). No upstream
# issue or MR link is recorded here yet; remove this once that release
# drops the unused variable.
foreach(np_name espressif__network_provisioning network_provisioning)
    idf_build_get_property(build_components BUILD_COMPONENTS)
    if("${np_name}" IN_LIST build_components)
        idf_component_get_property(np_dir ${np_name} COMPONENT_DIR)
        set_property(
            SOURCE "${np_dir}/src/scheme_ble.c"
            DIRECTORY "${np_dir}"
            APPEND PROPERTY COMPILE_OPTIONS
                -Wno-unused-variable
                -Wno-unused-but-set-variable
        )
        break()
    endif()
endforeach()

# The Tab5 BSP, LVGL, esp_lvgl_port and esp-audio-player warn on IRAM
# section attributes, ignored qualifiers, deprecated touch/DPI calls, unused
# locals, and (for esp_lcd_st7121) empty -D version macros that redefine the
# header's ESP_LCD_ST7121_VER_* symbols. IDF already passes
# -Wno-error=deprecated-declarations and -Wno-error=unused-*, then CI appends
# -Werror=deprecated-declarations and -Werror=unused-*. CMake keeps the first
# copy of an identical flag, so adding -Wno-error=<name> again does not move
# it after the -Werror=<name>. -Wno-<warning> is not already on the line, so
# it stays last and turns the diagnostic off. -Wno-error at the end still
# demotes a plain -Werror (the st7121 version-macro redefinition). This
# example's own main sources keep -Werror. esp_lvgl_port also builds sources
# in a separate lvgl_port_lib that COMPONENT_LIB does not cover.
set(_tab5_no_werror
    -Wno-error
    -Wno-attributes
    -Wno-ignored-qualifiers
    -Wno-deprecated-declarations
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    -Wno-unused-function
)
set(_tab5_warn_dirs
    m5stack_tab5
    esp_lcd_st7121
    lvgl__lvgl
    espressif__esp_lvgl_port
    chmorgan__esp-audio-player
)
idf_build_get_property(build_components BUILD_COMPONENTS)
foreach(cname ${_tab5_warn_dirs})
    if("${cname}" IN_LIST build_components)
        idf_component_get_property(clib ${cname} COMPONENT_LIB)
        get_target_property(_tab5_lib_type ${clib} TYPE)
        if(_tab5_lib_type STREQUAL "INTERFACE_LIBRARY")
            target_compile_options(${clib} INTERFACE ${_tab5_no_werror})
        else()
            target_compile_options(${clib} PRIVATE ${_tab5_no_werror})
        endif()
    endif()
endforeach()
if(TARGET lvgl_port_lib)
    target_compile_options(lvgl_port_lib PRIVATE ${_tab5_no_werror})
endif()

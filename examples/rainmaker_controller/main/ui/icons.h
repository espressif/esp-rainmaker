#pragma once

#include "lvgl.h"
#include "sdkconfig.h"

// Named icons used across the UI. Backed by Material Symbols Rounded when
// CONFIG_EXAMPLE_RM_UI_MATERIAL_ICONS=y, else LVGL's built-in symbol font.

#ifdef CONFIG_EXAMPLE_RM_UI_MATERIAL_ICONS

LV_FONT_DECLARE(material_symbols_32);
LV_FONT_DECLARE(material_symbols_64);

#define UI_ICON_FONT_M  (&material_symbols_32)
#define UI_ICON_FONT_L  (&material_symbols_64)

#define ICON_HOME           "\xEE\xA2\x8A"  // 0xE88A home
#define ICON_GRID           "\xEE\xA6\xB0"  // 0xE9B0 grid_view
#define ICON_BACK           "\xEE\x97\x84"  // 0xE5C4 arrow_back
#define ICON_CLOCK          "\xEE\x86\x92"  // 0xE192 access_time
#define ICON_WIFI           "\xEE\x98\xBE"  // 0xE63E wifi
#define ICON_WIFI_OFF       "\xEE\x99\x88"  // 0xE648 wifi_off
#define ICON_WIFI_ALERT     "\xEE\xBC\x9B"  // 0xEF1B android_wifi_3_bar_alert
#define ICON_WIFI_OK        "\xEE\xBC\x96"  // 0xEF16 android_wifi_3_bar
#define ICON_ROTATE         "\xEE\x87\x81"  // 0xE1C1 screen_rotation
#define ICON_SETTINGS       "\xEE\xA2\xB8"  // 0xE8B8 settings
#define ICON_ADD            "\xEE\x85\x95"  // 0xE145 add

#define ICON_SCENE_MORNING  "\xEE\x90\xB0"  // 0xE430 wb_sunny
#define ICON_SCENE_DAY      "\xEE\x94\x98"  // 0xE518 light_mode
#define ICON_SCENE_EVENING  "\xEE\x87\x86"  // 0xE1C6 wb_twilight
#define ICON_SCENE_NIGHT    "\xEE\xBD\x84"  // 0xEF44 bedtime
#define ICON_SCENE_PARTY    "\xEE\xA9\xA5"  // 0xEA65 celebration
#define ICON_SCENE_MOVIE    "\xEE\x80\xAC"  // 0xE02C movie
#define ICON_SCENE_AWAY     "\xEE\x95\xA6"  // 0xE566 directions_run
#define ICON_SCENE_READING  "\xEE\xA8\x99"  // 0xEA19 menu_book
#define ICON_SCENE_RELAX    "\xEE\x85\xAB"  // 0xE16B weekend (sofa)
#define ICON_SCENE_WORK     "\xEE\xA3\xB9"  // 0xE8F9 work
#define ICON_SCENE_DINNER   "\xEE\x95\xAC"  // 0xE56C restaurant
#define ICON_SCENE_WORKOUT  "\xEE\xAD\x83"  // 0xEB43 fitness_center

#define ICON_DEV_LIGHT      "\xEE\x83\xB0"  // 0xE0F0 lightbulb
#define ICON_DEV_FAN        "\xEF\x85\xA8"  // 0xF168 mode_fan
#define ICON_DEV_AC         "\xEF\xA2\xB5"  // 0xF8B5 climate_mini_split
#define ICON_DEV_BLINDS     "\xEE\x8A\x86"  // 0xE286 blinds
#define ICON_DEV_CURTAIN    "\xEE\xB0\x9E"  // 0xEC1E curtains
#define ICON_DEV_LIGHT_CEILING "\xEE\x94\x9C"  // 0xE51C light (ceiling)
#define ICON_DEV_LIGHT_NIGHT   "\xEE\xBF\x82"  // 0xEFC2 nightlight
#define ICON_DEV_LIGHT_FANCY   "\xEE\xA8\xA4"  // 0xEA24 emoji_objects (sparkle bulb)
#define ICON_DEV_THERMOSTAT    "\xEE\xA7\x8B"  // 0xE9CB thermostat

/* Shared between device and scene preset tables — table / dining pendant
 * lamp. Doubles as a lamp device icon and a "Dinner" scene icon. */
#define ICON_DINE_LAMP         "\xEF\x8A\x9B"  // 0xF29B dine_lamp

/* Additional device presets. */
#define ICON_DEV_LIGHT_FLOOR   "\xEE\x88\x9E"      // 0xE21E  floor_lamp
#define ICON_DEV_LIGHT_TABLE   "\xEE\x87\xB2"      // 0xE1F2  table_lamp
#define ICON_DEV_LIGHT_DOWN    "\xEF\x80\xAA"      // 0xF02A  hanging / downlight
/* 0xFFF75 lightstrip — Supplementary PUA codepoint (4-byte UTF-8). */
#define ICON_DEV_LIGHT_STRIP   "\xF3\xBF\xBD\xB5"  // 0xFFF75 lightstrip
#define ICON_DEV_OUTLET        "\xEE\xA1\x84"      // 0xE844  outlet (smart plug)
#define ICON_DEV_LOCK          "\xEE\xA2\x97"      // 0xE897  lock (smart lock)
#define ICON_DEV_BOLT          "\xEE\xA8\x8B"      // 0xEA0B  bolt (energy)

#else

#define UI_ICON_FONT_M  (&lv_font_montserrat_32)
#define UI_ICON_FONT_L  (&lv_font_montserrat_48)

#define ICON_HOME           LV_SYMBOL_HOME
#define ICON_GRID           LV_SYMBOL_LIST
#define ICON_BACK           LV_SYMBOL_LEFT
#define ICON_CLOCK          LV_SYMBOL_BELL
#define ICON_WIFI           LV_SYMBOL_WIFI
#define ICON_WIFI_OFF       LV_SYMBOL_WARNING
#define ICON_WIFI_ALERT     LV_SYMBOL_WARNING
#define ICON_WIFI_OK        LV_SYMBOL_WIFI
#define ICON_ROTATE         LV_SYMBOL_REFRESH
#define ICON_SETTINGS       LV_SYMBOL_SETTINGS
#define ICON_ADD            LV_SYMBOL_PLUS

#define ICON_SCENE_MORNING  LV_SYMBOL_EYE_OPEN
#define ICON_SCENE_DAY      LV_SYMBOL_REFRESH
#define ICON_SCENE_EVENING  LV_SYMBOL_TINT
#define ICON_SCENE_NIGHT    LV_SYMBOL_EYE_CLOSE
#define ICON_SCENE_PARTY    LV_SYMBOL_AUDIO
#define ICON_SCENE_MOVIE    LV_SYMBOL_VIDEO
#define ICON_SCENE_AWAY     LV_SYMBOL_POWER
#define ICON_SCENE_READING  LV_SYMBOL_FILE
#define ICON_SCENE_RELAX    LV_SYMBOL_PLAY
#define ICON_SCENE_WORK     LV_SYMBOL_DIRECTORY
#define ICON_SCENE_DINNER   LV_SYMBOL_PLUS
#define ICON_SCENE_WORKOUT  LV_SYMBOL_GPS

#define ICON_DEV_LIGHT      LV_SYMBOL_CHARGE
#define ICON_DEV_FAN        LV_SYMBOL_LOOP
#define ICON_DEV_AC         LV_SYMBOL_DOWN
#define ICON_DEV_BLINDS     LV_SYMBOL_SHUFFLE
#define ICON_DEV_CURTAIN    LV_SYMBOL_SHUFFLE
#define ICON_DEV_LIGHT_CEILING LV_SYMBOL_CHARGE
#define ICON_DEV_LIGHT_NIGHT   LV_SYMBOL_CHARGE
#define ICON_DEV_LIGHT_FANCY   LV_SYMBOL_CHARGE
#define ICON_DEV_THERMOSTAT    LV_SYMBOL_DOWN

#define ICON_DINE_LAMP         LV_SYMBOL_CHARGE
#define ICON_DEV_LIGHT_FLOOR   LV_SYMBOL_CHARGE
#define ICON_DEV_LIGHT_TABLE   LV_SYMBOL_CHARGE
#define ICON_DEV_LIGHT_DOWN    LV_SYMBOL_CHARGE
#define ICON_DEV_LIGHT_STRIP   LV_SYMBOL_CHARGE
#define ICON_DEV_OUTLET        LV_SYMBOL_CHARGE
#define ICON_DEV_LOCK          LV_SYMBOL_CHARGE
#define ICON_DEV_BOLT          LV_SYMBOL_CHARGE

#endif

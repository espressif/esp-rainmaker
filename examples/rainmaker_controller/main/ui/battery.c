#include "battery.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"

static const char *TAG = "ui_battery";

/* INA226 on the Tab5 system I2C bus. Same calibration the M5Stack
 * UserDemo uses: 5 mΩ shunt, 8.192 A full scale → current LSB 300 µA,
 * calibration register 3413. Bus voltage LSB is 1.25 mV. */
#define INA226_ADDR       0x41
#define INA226_REG_CONFIG 0x00
#define INA226_REG_BUS    0x02
#define INA226_REG_CURRENT 0x04
#define INA226_REG_MFG    0xFE
#define INA226_MFG_ID     0x5449
#define INA226_CAL        3413
/* AVG=16, VBUSCT=1.1 ms, VSHCT=1.1 ms, mode=shunt+bus continuous. */
#define INA226_CONFIG     0x0527
/* Current LSB is 300 µA with the calibration above. Into the pack is
 * negative. -40 mA is well clear of the offset and of the few-mA
 * sense-mosfet trickle seen with no pack. */
#define CHARGE_ON_LSB     (-130)

static i2c_master_dev_handle_t s_dev;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ui_battery_t s_sample;
static bool s_started;

static esp_err_t reg_read(uint8_t reg, uint16_t *out)
{
    uint8_t buf[2];
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, buf, 2, 50);
    if (err != ESP_OK) return err;
    *out = ((uint16_t)buf[0] << 8) | buf[1];
    return ESP_OK;
}

static esp_err_t reg_write(uint8_t reg, uint16_t val)
{
    uint8_t buf[3] = { reg, (uint8_t)(val >> 8), (uint8_t)val };
    return i2c_master_transmit(s_dev, buf, 3, 50);
}

/* Piecewise 2S curve. Empty is the pack cutoff (~6.0 V); full is the
 * IP2326 charge voltage (8.4 V). Linear between the knees. */
static int percent_from_mv(int mv)
{
    static const struct { int mv; int pct; } curve[] = {
        { 6000, 0 },
        { 6600, 5 },
        { 7000, 15 },
        { 7200, 30 },
        { 7400, 45 },
        { 7600, 60 },
        { 7800, 75 },
        { 8000, 88 },
        { 8200, 96 },
        { 8400, 100 },
    };
    if (mv <= curve[0].mv) return 0;
    if (mv >= curve[9].mv) return 100;
    for (int i = 1; i < 10; i++) {
        if (mv > curve[i].mv) continue;
        int span = curve[i].mv - curve[i - 1].mv;
        int rise = curve[i].pct - curve[i - 1].pct;
        return curve[i - 1].pct + (mv - curve[i - 1].mv) * rise / span;
    }
    return 100;
}

static void publish(bool valid, int percent, bool charging)
{
    portENTER_CRITICAL(&s_mux);
    s_sample.valid = valid;
    s_sample.percent = percent;
    s_sample.charging = charging;
    portEXIT_CRITICAL(&s_mux);
}

/* The IP2326 CHG_STAT pin (E2.P6) is an LED driver: high in trickle
 * charge, and it flashes on a fault. A single high read therefore
 * shows the bolt while the pack is just sitting there. Current into
 * the pack does not do that. Two conversions must both be past the
 * threshold, so one noisy sample cannot turn the bolt on. */
static bool current_is_charging(int *ma_out)
{
    uint16_t raw = 0;
    if (reg_read(INA226_REG_CURRENT, &raw) != ESP_OK) return false;
    int16_t first = (int16_t)raw;
    vTaskDelay(pdMS_TO_TICKS(50));
    if (reg_read(INA226_REG_CURRENT, &raw) != ESP_OK) return false;
    int16_t second = (int16_t)raw;
    if (ma_out) *ma_out = (int)second * 3 / 10; /* 300 µA → mA */
    return first <= CHARGE_ON_LSB && second <= CHARGE_ON_LSB;
}

static void sample_once(bool log_it)
{
    uint16_t raw = 0;
    if (reg_read(INA226_REG_BUS, &raw) != ESP_OK) {
        publish(false, 0, false);
        return;
    }
    int mv = (int)((raw * 125) / 100); /* 1.25 mV per bit */
    /* Below ~5.5 V is an empty socket or the sense-mosfet trickle,
     * not a 2S pack. Hide the indicator instead of showing 0%. */
    if (mv < 5500 || mv > 9000) {
        publish(false, 0, false);
        if (log_it) ESP_LOGW(TAG, "bus %d mV is not a 2S pack", mv);
        return;
    }
    int pct = percent_from_mv(mv);
    int ma = 0;
    bool charging = current_is_charging(&ma);
    publish(true, pct, charging);
    static bool have_prev;
    static bool prev_charging;
    if (log_it || !have_prev || prev_charging != charging) {
        ESP_LOGI(TAG, "battery %d mV  %d mA  %d%%  %s", mv, ma, pct,
                 charging ? "charging" : "not charging");
    }
    have_prev = true;
    prev_charging = charging;
}

static void battery_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(250));

    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = INA226_ADDR,
        .scl_speed_hz    = 400000,
    };
    if (!bus || i2c_master_bus_add_device(bus, &cfg, &s_dev) != ESP_OK) {
        ESP_LOGW(TAG, "INA226 not added");
        vTaskDelete(NULL);
        return;
    }
    uint16_t mfg = 0;
    if (reg_read(INA226_REG_MFG, &mfg) != ESP_OK || mfg != INA226_MFG_ID) {
        ESP_LOGW(TAG, "INA226 id 0x%04x", mfg);
        vTaskDelete(NULL);
        return;
    }
    if (reg_write(INA226_REG_CONFIG, INA226_CONFIG) != ESP_OK ||
        reg_write(0x05, INA226_CAL) != ESP_OK) {
        ESP_LOGW(TAG, "INA226 config failed");
        vTaskDelete(NULL);
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    sample_once(true);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        sample_once(false);
    }
}

void ui_battery_start(void)
{
    if (s_started) return;
    s_started = true;
    if (xTaskCreate(battery_task, "battery", 4096, NULL, 3, NULL) != pdPASS) {
        s_started = false;
        ESP_LOGW(TAG, "task create failed");
    }
}

bool ui_battery_get(ui_battery_t *out)
{
    if (!out) return false;
    portENTER_CRITICAL(&s_mux);
    *out = s_sample;
    portEXIT_CRITICAL(&s_mux);
    return out->valid;
}

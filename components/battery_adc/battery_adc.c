#include "battery_adc.h"

#include <stdbool.h>
#include <stdint.h>

#include "app_state.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "BatteryADC";

#if ECHO_FEATURE_BATTERY_ADC
static adc_oneshot_unit_handle_t s_adc_handle;
static adc_cali_handle_t s_adc_cali_handle;
static bool s_adc_calibrated = false;
static bool s_battery_log_initialized = false;
static int s_last_logged_battery_mv = 0;
static uint64_t s_last_battery_log_ms = 0;
static int s_low_battery_sample_count = 0;
static int s_recover_battery_sample_count = 0;

static void configure_adc_power(void)
{
    ESP_LOGI(TAG, "Configuring ADC power switch GPIO");
    gpio_reset_pin(BATTERY_ADC_POWER_GPIO);
    gpio_set_direction(BATTERY_ADC_POWER_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(BATTERY_ADC_POWER_GPIO, 0);
}

static bool adc_calibration_init(adc_unit_t unit, adc_channel_t channel, adc_atten_t atten,
                                 adc_cali_handle_t *out_handle)
{
    adc_cali_handle_t handle = NULL;
    esp_err_t ret = ESP_FAIL;
    bool calibrated = false;

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t curve_fitting_config = {
        .unit_id = unit,
        .chan = channel,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ret = adc_cali_create_scheme_curve_fitting(&curve_fitting_config, &handle);
    if (ret == ESP_OK) {
        calibrated = true;
        ESP_LOGI(TAG, "ADC calibration scheme: Curve Fitting");
    }
#endif

#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    if (!calibrated) {
        adc_cali_line_fitting_config_t line_fitting_config = {
            .unit_id = unit,
            .atten = atten,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        ret = adc_cali_create_scheme_line_fitting(&line_fitting_config, &handle);
        if (ret == ESP_OK) {
            calibrated = true;
            ESP_LOGI(TAG, "ADC calibration scheme: Line Fitting");
        }
    }
#endif

    *out_handle = handle;

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "ADC calibration initialized");
    } else if (ret == ESP_ERR_NOT_SUPPORTED || !calibrated) {
        ESP_LOGW(TAG, "ADC calibration is not supported, raw data will still be reported");
    } else {
        ESP_LOGE(TAG, "ADC calibration init failed: %s", esp_err_to_name(ret));
    }

    return calibrated;
}

static void configure_adc(void)
{
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = BATTERY_ADC_MEASURE_UNIT,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config, &s_adc_handle));

    adc_oneshot_chan_cfg_t channel_config = {
        .atten = BATTERY_ADC_MEASURE_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc_handle, BATTERY_ADC_MEASURE_CHANNEL,
                                               &channel_config));

    s_adc_calibrated = adc_calibration_init(BATTERY_ADC_MEASURE_UNIT, BATTERY_ADC_MEASURE_CHANNEL,
                                            BATTERY_ADC_MEASURE_ATTEN, &s_adc_cali_handle);

    ESP_LOGI(TAG, "ADC configured: GPIO8, ADC1 channel %d", BATTERY_ADC_MEASURE_CHANNEL);
}

static int battery_voltage_from_adc_mv(int adc_mv)
{
    const int64_t divider_top = BATTERY_DIVIDER_TOP_OHM;
    const int64_t divider_bottom = BATTERY_DIVIDER_BOTTOM_OHM;
    const int64_t numerator =
        (int64_t)adc_mv * (divider_top + divider_bottom) * BATTERY_CAL_FACTOR_PPM;
    const int64_t denominator = divider_bottom * 1000000LL;

    return (int)((numerator + denominator / 2) / denominator);
}

static uint64_t battery_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static bool battery_log_interval_elapsed(uint64_t now_ms)
{
    return s_last_battery_log_ms == 0 || now_ms - s_last_battery_log_ms >= BATTERY_LOG_INTERVAL_MS;
}

static void log_battery_reading(int raw, bool voltage_valid, int adc_voltage_mv, int battery_voltage_mv)
{
    if (voltage_valid) {
        ESP_LOGI(TAG, "Battery sample: raw=%d, adc=%d mV, battery=%d mV (%d.%03d V)",
                 raw,
                 adc_voltage_mv,
                 battery_voltage_mv,
                 battery_voltage_mv / 1000,
                 battery_voltage_mv % 1000);
        s_last_logged_battery_mv = battery_voltage_mv;
    } else if (adc_voltage_mv > 0 || raw > 0) {
        ESP_LOGI(TAG, "Battery sample: raw=%d, adc=%d mV, battery=%d mV (implausible)",
                 raw, adc_voltage_mv, battery_voltage_mv);
    } else {
        ESP_LOGI(TAG, "Battery sample: raw=%d, battery voltage unavailable", raw);
    }

    s_battery_log_initialized = true;
    s_last_battery_log_ms = battery_now_ms();
}

static bool should_log_battery_sample(bool voltage_valid, int battery_voltage_mv)
{
    uint64_t now_ms = battery_now_ms();
    if (!s_battery_log_initialized || battery_log_interval_elapsed(now_ms)) {
        return true;
    }

    if (voltage_valid) {
        int delta_mv = battery_voltage_mv - s_last_logged_battery_mv;
        if (delta_mv < 0) {
            delta_mv = -delta_mv;
        }
        return delta_mv >= BATTERY_LOG_DELTA_MV;
    }

    return false;
}

static bool is_plausible_battery_voltage(int battery_voltage_mv)
{
    return battery_voltage_mv >= BATTERY_VALID_MIN_MV &&
           battery_voltage_mv <= BATTERY_VALID_MAX_MV;
}

static void update_low_battery_state(bool voltage_valid, int battery_voltage_mv)
{
    if (app_state_usb_present()) {
        s_low_battery_sample_count = 0;
        s_recover_battery_sample_count = 0;
        if (app_state_battery_low()) {
            app_state_update_battery_low(false);
        }
        app_state_clear_sleep_request();
        return;
    }

    if (!voltage_valid) {
        s_low_battery_sample_count = 0;
        s_recover_battery_sample_count = 0;
        return;
    }

    if (battery_voltage_mv <= BATTERY_LOW_THRESHOLD_MV) {
        s_low_battery_sample_count++;
        s_recover_battery_sample_count = 0;
    } else if (battery_voltage_mv >= BATTERY_LOW_RECOVER_MV) {
        s_recover_battery_sample_count++;
        s_low_battery_sample_count = 0;
    } else {
        s_low_battery_sample_count = 0;
        s_recover_battery_sample_count = 0;
    }

    if (!app_state_battery_low() && s_low_battery_sample_count >= BATTERY_LOW_CONFIRM_SAMPLES) {
        ESP_LOGW(TAG, "Low battery protection triggered: %d mV", battery_voltage_mv);
        app_state_update_battery_low(true);
        app_state_request_sleep("low battery");
    } else if (app_state_battery_low() && s_recover_battery_sample_count >= BATTERY_LOW_CONFIRM_SAMPLES) {
        app_state_update_battery_low(false);
        app_state_clear_sleep_request();
    }
}

static void read_adc_once(bool *out_voltage_valid, int *out_battery_mv)
{
    int raw = 0;
    int adc_voltage_mv = 0;
    int battery_voltage_mv = 0;
    bool voltage_valid = false;

    if (out_voltage_valid) {
        *out_voltage_valid = false;
    }
    if (out_battery_mv) {
        *out_battery_mv = 0;
    }

    gpio_set_level(BATTERY_ADC_POWER_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(BATTERY_ADC_POWER_SETTLE_MS));

    esp_err_t err = adc_oneshot_read(s_adc_handle, BATTERY_ADC_MEASURE_CHANNEL, &raw);

    // Always turn off the divider power switch immediately after sampling to prevent leakage.
    gpio_set_level(BATTERY_ADC_POWER_GPIO, 0);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADC read failed: %s", esp_err_to_name(err));
        return;
    }

    if (s_adc_calibrated) {
        err = adc_cali_raw_to_voltage(s_adc_cali_handle, raw, &adc_voltage_mv);
        if (err == ESP_OK) {
            battery_voltage_mv = battery_voltage_from_adc_mv(adc_voltage_mv);
            voltage_valid = is_plausible_battery_voltage(battery_voltage_mv);
        } else {
            ESP_LOGE(TAG, "ADC calibration conversion failed: %s", esp_err_to_name(err));
        }
    }

    if (should_log_battery_sample(voltage_valid, battery_voltage_mv)) {
        log_battery_reading(raw, voltage_valid, adc_voltage_mv, battery_voltage_mv);
    }

    app_state_update_adc(raw, voltage_valid, adc_voltage_mv, battery_voltage_mv);
    update_low_battery_state(voltage_valid, battery_voltage_mv);

    if (out_voltage_valid) {
        *out_voltage_valid = voltage_valid;
    }
    if (out_battery_mv) {
        *out_battery_mv = battery_voltage_mv;
    }
}

static uint32_t battery_next_sample_interval_ms(bool voltage_valid, int battery_voltage_mv)
{
    if (app_state_usb_present()) {
        return BATTERY_ADC_SAMPLE_INTERVAL_USB_MS;
    }

    if (app_state_battery_low() ||
        s_low_battery_sample_count > 0 ||
        s_recover_battery_sample_count > 0 ||
        (voltage_valid && battery_voltage_mv < BATTERY_LOW_RECOVER_MV)) {
        return BATTERY_ADC_SAMPLE_INTERVAL_LOW_MS;
    }

    return BATTERY_ADC_SAMPLE_INTERVAL_BATTERY_MS;
}

static void battery_adc_task(void *arg)
{
    (void)arg;

    while (1) {
        bool voltage_valid = false;
        int battery_voltage_mv = 0;
        read_adc_once(&voltage_valid, &battery_voltage_mv);
        uint32_t interval_ms = battery_next_sample_interval_ms(voltage_valid, battery_voltage_mv);
        vTaskDelay(pdMS_TO_TICKS(interval_ms));
    }
}
#endif

void battery_adc_start(void)
{
#if ECHO_FEATURE_BATTERY_ADC
    configure_adc_power();
    configure_adc();

    if (xTaskCreate(battery_adc_task, "battery_adc", 1024*3, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create battery ADC task");
    }
#else
    ESP_LOGI(TAG, "Battery ADC is disabled");
#endif
}

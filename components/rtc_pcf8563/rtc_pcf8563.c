#include "rtc_pcf8563.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app_state.h"
#include "pcf8563.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "RTC";

#if ECHO_FEATURE_RTC
static i2c_dev_t s_rtc;
static volatile bool s_rtc_ready;
static volatile echo_time_source_t s_time_source = ECHO_TIME_SOURCE_INVALID;
static uint64_t s_last_rtc_log_ms;
static const int32_t s_timezone_offset_seconds = RTC_TIMEZONE_OFFSET_SECONDS;

#if RTC_WRITE_TIME_ON_BOOT
static int month_from_name(const char *name)
{
    static const char *months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };

    for (int i = 0; i < 12; i++) {
        if (strcmp(name, months[i]) == 0) {
            return i;
        }
    }

    return 0;
}

static int weekday_from_date(int year, int month, int day)
{
    if (month < 3) {
        month += 12;
        year--;
    }

    int k = year % 100;
    int j = year / 100;
    int h = (day + (13 * (month + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;

    return (h + 6) % 7;
}

static struct tm compile_time_to_tm(void)
{
    char month_name[4] = {0};
    int year = 0;
    int month_day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;

    sscanf(__DATE__, "%3s %d %d", month_name, &month_day, &year);
    sscanf(__TIME__, "%d:%d:%d", &hour, &minute, &second);

    int month = month_from_name(month_name);

    struct tm time = {
        .tm_year = year - 1900,
        .tm_mon = month,
        .tm_mday = month_day,
        .tm_hour = hour,
        .tm_min = minute,
        .tm_sec = second,
        .tm_wday = weekday_from_date(year, month + 1, month_day),
        .tm_isdst = -1,
    };

    return time;
}
#endif

static void log_time(const char *prefix, const struct tm *time, bool valid)
{
    ESP_LOGI(TAG, "%s%04d-%02d-%02d %02d:%02d:%02d, %s, source=%s",
             prefix,
             time->tm_year + 1900,
             time->tm_mon + 1,
             time->tm_mday,
             time->tm_hour,
             time->tm_min,
             time->tm_sec,
             valid ? "valid" : "not valid",
             app_state_time_source_name(s_time_source));
    s_last_rtc_log_ms = (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static uint64_t rtc_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static bool rtc_log_interval_elapsed(uint64_t now_ms)
{
    return s_last_rtc_log_ms == 0 || now_ms - s_last_rtc_log_ms >= RTC_LOG_INTERVAL_MS;
}

static echo_time_source_t source_for_read_time(bool valid)
{
    if (!valid) {
        return ECHO_TIME_SOURCE_INVALID;
    }

    echo_time_source_t source = s_time_source;
    return source == ECHO_TIME_SOURCE_INVALID ? ECHO_TIME_SOURCE_RTC : source;
}

static int64_t rtc_days_from_civil(int year, unsigned month, unsigned day)
{
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned doy = (153U * (month + (month > 2 ? (unsigned)-3 : 9U)) + 2U) / 5U + day - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
}

static time_t rtc_tm_to_unix_utc(const struct tm *time)
{
    if (!time) {
        return (time_t)0;
    }

    int64_t days = rtc_days_from_civil(time->tm_year + 1900,
                                       (unsigned)time->tm_mon + 1U,
                                       (unsigned)time->tm_mday);
    int64_t seconds = days * 86400LL + (int64_t)time->tm_hour * 3600LL +
                      (int64_t)time->tm_min * 60LL + (int64_t)time->tm_sec;
    return (time_t)seconds;
}

static time_t rtc_unix_utc_to_local(time_t unix_time)
{
    return unix_time + (time_t)s_timezone_offset_seconds;
}

static time_t rtc_unix_local_to_utc(time_t unix_time)
{
    return unix_time - (time_t)s_timezone_offset_seconds;
}

static void mark_rtc_unavailable(const char *last_error)
{
    s_rtc_ready = false;
    s_time_source = ECHO_TIME_SOURCE_INVALID;
    app_state_update_rtc(false, NULL, false, ECHO_TIME_SOURCE_INVALID, last_error);
}

static void scan_i2c_bus(void)
{
    int found = 0;

    ESP_LOGI(TAG, "Scanning I2C bus SDA=%d SCL=%d", RTC_I2C_SDA_GPIO, RTC_I2C_SCL_GPIO);

    for (uint8_t addr = 0x03; addr < 0x78; addr++) {
        i2c_dev_t dev = {
                .port = RTC_I2C_PORT,
                .addr = addr,
                .cfg = {
                    .sda_io_num = RTC_I2C_SDA_GPIO,
                    .scl_io_num = RTC_I2C_SCL_GPIO,
                    .sda_pullup_en = RTC_I2C_INTERNAL_PULLUPS,
                    .scl_pullup_en = RTC_I2C_INTERNAL_PULLUPS,
                    .master.clk_speed = RTC_I2C_FREQ_HZ,
                },
        };

        if (i2c_dev_check_present(&dev) == ESP_OK) {
            ESP_LOGI(TAG, "I2C device found at 0x%02x", addr);
            found++;
        }
    }

    if (found == 0) {
        ESP_LOGW(TAG, "No I2C devices found");
    }
}

static void recover_i2c_bus(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << RTC_I2C_SDA_GPIO) | (1ULL << RTC_I2C_SCL_GPIO),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = RTC_I2C_INTERNAL_PULLUPS ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    gpio_set_level(RTC_I2C_SDA_GPIO, 1);
    gpio_set_level(RTC_I2C_SCL_GPIO, 1);
    esp_rom_delay_us(5);

    for (int i = 0; i < 9; i++) {
        gpio_set_level(RTC_I2C_SCL_GPIO, 0);
        esp_rom_delay_us(5);
        gpio_set_level(RTC_I2C_SCL_GPIO, 1);
        esp_rom_delay_us(5);
    }

    /* Emit an explicit STOP condition so PCF8563 exits any partial transfer */
    gpio_set_level(RTC_I2C_SDA_GPIO, 0);
    esp_rom_delay_us(5);
    gpio_set_level(RTC_I2C_SCL_GPIO, 1);
    esp_rom_delay_us(5);
    gpio_set_level(RTC_I2C_SDA_GPIO, 1);
    esp_rom_delay_us(5);

    gpio_reset_pin(RTC_I2C_SDA_GPIO);
    gpio_reset_pin(RTC_I2C_SCL_GPIO);
}

static esp_err_t configure_rtc(void)
{
    memset(&s_rtc, 0, sizeof(s_rtc));

    recover_i2c_bus();

    ESP_ERROR_CHECK(i2cdev_init());
    ESP_ERROR_CHECK(pcf8563_init_desc(&s_rtc, RTC_I2C_PORT, RTC_I2C_SDA_GPIO, RTC_I2C_SCL_GPIO));

    s_rtc.cfg.sda_pullup_en = RTC_I2C_INTERNAL_PULLUPS;
    s_rtc.cfg.scl_pullup_en = RTC_I2C_INTERNAL_PULLUPS;
    s_rtc.cfg.master.clk_speed = RTC_I2C_FREQ_HZ;

    esp_err_t err = i2c_dev_check_present(&s_rtc);
    if (err != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(50));
        err = i2c_dev_check_present(&s_rtc);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCF8563 not found at 0x%02x: %s",
                 PCF8563_I2C_ADDR, esp_err_to_name(err));
        if (err == ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "Skipping I2C scan because the bus timed out; check SDA/SCL pull-ups and wiring");
        } else {
            scan_i2c_bus();
        }
        return err;
    }

    ESP_LOGI(TAG, "PCF8563 found at 0x%02x, SDA=%d, SCL=%d",
             PCF8563_I2C_ADDR, RTC_I2C_SDA_GPIO, RTC_I2C_SCL_GPIO);
    s_rtc_ready = true;

    return ESP_OK;
}

bool rtc_pcf8563_is_ready(void)
{
    return s_rtc_ready;
}

echo_time_source_t rtc_pcf8563_get_time_source(void)
{
    return s_time_source;
}

esp_err_t rtc_pcf8563_get_time(struct tm *time, bool *valid)
{
    if (!time || !valid) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_rtc_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    return pcf8563_get_time(&s_rtc, time, valid);
}

esp_err_t rtc_pcf8563_set_time(const struct tm *time, echo_time_source_t source)
{
    if (!time) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_rtc_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    struct tm rtc_time = *time;
    esp_err_t err = pcf8563_set_time(&s_rtc, &rtc_time);
    if (err != ESP_OK) {
        mark_rtc_unavailable(esp_err_to_name(err));
        return err;
    }

    s_time_source = source == ECHO_TIME_SOURCE_INVALID ? ECHO_TIME_SOURCE_RTC : source;
    app_state_update_rtc(true, &rtc_time, true, s_time_source, NULL);
    log_time("RTC set to ", &rtc_time, true);

    struct timeval tv = { .tv_sec = mktime(&rtc_time), .tv_usec = 0 };
    if (tv.tv_sec > 0) {
        settimeofday(&tv, NULL);
    }

    return ESP_OK;
}

esp_err_t rtc_pcf8563_set_unix_time(time_t unix_time, echo_time_source_t source)
{
    struct tm rtc_time = {0};
    time_t local_unix_time = rtc_unix_utc_to_local(unix_time);
    if (!gmtime_r(&local_unix_time, &rtc_time)) {
        return ESP_FAIL;
    }

    rtc_time.tm_isdst = -1;
    return rtc_pcf8563_set_time(&rtc_time, source);
}

esp_err_t rtc_pcf8563_get_unix_time(time_t *unix_time, bool *valid)
{
    if (!unix_time) {
        return ESP_ERR_INVALID_ARG;
    }

    struct tm rtc_time = {0};
    bool rtc_valid = false;
    esp_err_t err = rtc_pcf8563_get_time(&rtc_time, &rtc_valid);
    if (valid) {
        *valid = rtc_valid;
    }
    if (err != ESP_OK) {
        return err;
    }
    if (!rtc_valid) {
        return ESP_ERR_INVALID_STATE;
    }

    time_t local_unix_time = rtc_tm_to_unix_utc(&rtc_time);
    *unix_time = rtc_unix_local_to_utc(local_unix_time);
    return ESP_OK;
}

bool rtc_pcf8563_format_timestamp(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) {
        return false;
    }

    bool valid = false;
    struct tm rtc_time = {0};
    if (rtc_pcf8563_get_time(&rtc_time, &valid) != ESP_OK || !valid) {
        buffer[0] = '\0';
        return false;
    }

    int written = snprintf(buffer, buffer_size, "REC_%04d%02d%02d_%02d%02d%02d",
                           rtc_time.tm_year + 1900,
                           rtc_time.tm_mon + 1,
                           rtc_time.tm_mday,
                           rtc_time.tm_hour,
                           rtc_time.tm_min,
                           rtc_time.tm_sec);
    if (written < 0 || (size_t)written >= buffer_size) {
        buffer[0] = '\0';
        return false;
    }

    return true;
}

static void rtc_task(void *arg)
{
    (void)arg;
    esp_err_t init_err = configure_rtc();
    bool rtc_ready = init_err == ESP_OK;
    if (!rtc_ready) {
        mark_rtc_unavailable(esp_err_to_name(init_err));
    } else {
        app_state_update_rtc(true, NULL, false, ECHO_TIME_SOURCE_INVALID, NULL);
    }

#if RTC_WRITE_TIME_ON_BOOT
    if (rtc_ready) {
        bool rtc_has_valid_time = false;
        struct tm existing_time = {0};
        rtc_pcf8563_get_time(&existing_time, &rtc_has_valid_time);

        if (rtc_has_valid_time) {
            ESP_LOGI(TAG, "RTC has valid backup time, skipping compile-time overwrite");
            s_time_source = ECHO_TIME_SOURCE_RTC;
            app_state_update_rtc(true, &existing_time, true,
                                 ECHO_TIME_SOURCE_RTC, NULL);
        } else {
            ESP_LOGI(TAG, "RTC lost power (VL=1), writing compile time");
            struct tm time = compile_time_to_tm();
            esp_err_t err = rtc_pcf8563_set_time(&time, ECHO_TIME_SOURCE_COMPILE);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to set PCF8563 time: %s", esp_err_to_name(err));
                rtc_ready = false;
                mark_rtc_unavailable(esp_err_to_name(err));
            }
        }
    }
#endif

    while (1) {
        if (rtc_ready) {
            bool valid = false;
            struct tm time = {0};
            esp_err_t err = rtc_pcf8563_get_time(&time, &valid);
            uint64_t now_ms = rtc_now_ms();

            if (err == ESP_OK) {
                if (rtc_log_interval_elapsed(now_ms)) {
                    log_time("RTC time: ", &time, valid);
                }
                app_state_update_rtc(true, &time, valid, source_for_read_time(valid), NULL);
            } else {
                ESP_LOGE(TAG, "Failed to read PCF8563: %s", esp_err_to_name(err));
                rtc_ready = false;
                mark_rtc_unavailable(esp_err_to_name(err));
            }
        } else {
            uint64_t now_ms = rtc_now_ms();
            if (rtc_log_interval_elapsed(now_ms)) {
                ESP_LOGW(TAG, "RTC is not ready; check PCF8563 wiring and power");
                s_last_rtc_log_ms = now_ms;
            }
            mark_rtc_unavailable("not ready");
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif

void rtc_pcf8563_start(void)
{
#if ECHO_FEATURE_RTC
    if (xTaskCreate(rtc_task, "rtc_pcf8563", 1024*3, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create RTC task");
    }
#else
    ESP_LOGI(TAG, "RTC is disabled");
#endif
}

#if !ECHO_FEATURE_RTC
bool rtc_pcf8563_is_ready(void)
{
    return false;
}

echo_time_source_t rtc_pcf8563_get_time_source(void)
{
    return ECHO_TIME_SOURCE_INVALID;
}

esp_err_t rtc_pcf8563_get_time(struct tm *time, bool *valid)
{
    (void)time;
    (void)valid;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t rtc_pcf8563_get_unix_time(time_t *unix_time, bool *valid)
{
    (void)unix_time;
    (void)valid;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t rtc_pcf8563_set_time(const struct tm *time, echo_time_source_t source)
{
    (void)time;
    (void)source;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t rtc_pcf8563_set_unix_time(time_t unix_time, echo_time_source_t source)
{
    (void)unix_time;
    (void)source;
    return ESP_ERR_NOT_SUPPORTED;
}

bool rtc_pcf8563_format_timestamp(char *buffer, size_t buffer_size)
{
    if (buffer && buffer_size > 0) {
        buffer[0] = '\0';
    }
    return false;
}
#endif

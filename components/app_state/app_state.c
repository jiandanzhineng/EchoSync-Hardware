#include "app_state.h"

#include <string.h>

#include "board_config.h"
#include "config_store.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

static const char *TAG = "ModuleInfo";

static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static echo_app_status_t s_status;

const char *app_state_time_source_name(echo_time_source_t source)
{
    switch (source) {
    case ECHO_TIME_SOURCE_RTC:
        return "rtc";
    case ECHO_TIME_SOURCE_COMPILE:
        return "compile";
    case ECHO_TIME_SOURCE_BLE:
        return "ble";
    case ECHO_TIME_SOURCE_SNTP:
        return "sntp";
    case ECHO_TIME_SOURCE_INVALID:
    default:
        return "invalid";
    }
}

static const char *chip_model_name(esp_chip_model_t model)
{
    switch (model) {
    case CHIP_ESP32:
        return "ESP32";
    case CHIP_ESP32S2:
        return "ESP32-S2";
    case CHIP_ESP32S3:
        return "ESP32-S3";
    case CHIP_ESP32C3:
        return "ESP32-C3";
    case CHIP_ESP32C2:
        return "ESP32-C2";
    case CHIP_ESP32C6:
        return "ESP32-C6";
    case CHIP_ESP32H2:
        return "ESP32-H2";
    case CHIP_ESP32P4:
        return "ESP32-P4";
#if defined(CONFIG_IDF_TARGET_ESP32C61)
    case CHIP_ESP32C61:
        return "ESP32-C61";
#endif
#if defined(CONFIG_IDF_TARGET_ESP32C5)
    case CHIP_ESP32C5:
        return "ESP32-C5";
#endif
#if defined(CONFIG_IDF_TARGET_ESP32H21)
    case CHIP_ESP32H21:
        return "ESP32-H21";
#endif
#if defined(CONFIG_IDF_TARGET_ESP32H4)
    case CHIP_ESP32H4:
        return "ESP32-H4";
#endif
    default:
        return "Unknown";
    }
}

static void app_state_update_module_info(void)
{
    esp_chip_info_t chip_info = {0};
    uint32_t flash_size = 0;
    size_t psram_size = 0;
    bool psram_initialized = false;

    esp_chip_info(&chip_info);
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK) {
        flash_size = 0;
    }

#if CONFIG_SPIRAM
    psram_initialized = esp_psram_is_initialized();
    if (psram_initialized) {
        psram_size = esp_psram_get_size();
    }
#endif

    portENTER_CRITICAL(&s_status_lock);
    strlcpy(s_status.chip_model, chip_model_name(chip_info.model), sizeof(s_status.chip_model));
    s_status.chip_cores = chip_info.cores;
    s_status.chip_revision = chip_info.revision;
    s_status.chip_features = chip_info.features;
    s_status.flash_size_mb = flash_size / (1024 * 1024);
    s_status.psram_initialized = psram_initialized;
    s_status.psram_size_mb = psram_size / (1024 * 1024);
    portEXIT_CRITICAL(&s_status_lock);

    ESP_LOGI(TAG, "Module: %s, %u cores, rev %u, flash %lu MB, PSRAM %s%lu MB",
             chip_model_name(chip_info.model),
             (unsigned)chip_info.cores,
             (unsigned)chip_info.revision,
             (unsigned long)(flash_size / (1024 * 1024)),
             psram_initialized ? "" : "not initialized, ",
             (unsigned long)(psram_size / (1024 * 1024)));
}

void app_state_init(void)
{
    portENTER_CRITICAL(&s_status_lock);
    memset(&s_status, 0, sizeof(s_status));
    s_status.ble_enabled = ECHO_FEATURE_BLE_CONFIG;
    s_status.wifi_enabled = true;
    s_status.adc_enabled = ECHO_FEATURE_BATTERY_ADC;
    s_status.sd_enabled = ECHO_FEATURE_SD_CARD;
    s_status.audio_enabled = ECHO_FEATURE_I2S_AUDIO;
    s_status.audio_gain_q8 = AUDIO_GAIN_DEFAULT_Q8;
    s_status.audio_agc_gain_q8 = 256;
    s_status.agc_enabled = AGC_DEFAULT_ENABLED;
    s_status.agc_target_q8 = AGC_DEFAULT_TARGET;
    s_status.audio_slice_seconds = CONFIG_STORE_RECORD_SLICE_SECONDS_DEFAULT;
    s_status.cpu_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    portEXIT_CRITICAL(&s_status_lock);

    app_state_update_module_info();
}

void app_state_get(echo_app_status_t *out)
{
    portENTER_CRITICAL(&s_status_lock);
    *out = s_status;
    portEXIT_CRITICAL(&s_status_lock);
}

bool app_state_usb_present(void)
{
    bool present = false;

    portENTER_CRITICAL(&s_status_lock);
    present = s_status.usb_present;
    portEXIT_CRITICAL(&s_status_lock);

    return present;
}

bool app_state_audio_ready(void)
{
    bool ready = false;

    portENTER_CRITICAL(&s_status_lock);
    ready = s_status.audio_ready;
    portEXIT_CRITICAL(&s_status_lock);

    return ready;
}

bool app_state_sd_mounted(void)
{
    bool mounted = false;

    portENTER_CRITICAL(&s_status_lock);
    mounted = s_status.sd_mounted;
    portEXIT_CRITICAL(&s_status_lock);

    return mounted;
}

bool app_state_wifi_sta_connected(void)
{
    bool connected = false;

    portENTER_CRITICAL(&s_status_lock);
    connected = s_status.wifi_sta_connected;
    portEXIT_CRITICAL(&s_status_lock);

    return connected;
}

bool app_state_battery_low(void)
{
    bool low = false;

    portENTER_CRITICAL(&s_status_lock);
    low = s_status.battery_low;
    portEXIT_CRITICAL(&s_status_lock);

    return low;
}

bool app_state_sleep_pending(void)
{
    bool pending = false;

    portENTER_CRITICAL(&s_status_lock);
    pending = s_status.sleep_pending;
    portEXIT_CRITICAL(&s_status_lock);

    return pending;
}

uint32_t app_state_audio_gain_q8(void)
{
    uint32_t gain_q8 = AUDIO_GAIN_DEFAULT_Q8;

    portENTER_CRITICAL(&s_status_lock);
    gain_q8 = s_status.audio_gain_q8;
    portEXIT_CRITICAL(&s_status_lock);

    return gain_q8;
}

uint8_t app_state_agc_enabled(void)
{
    uint8_t enabled = AGC_DEFAULT_ENABLED;

    portENTER_CRITICAL(&s_status_lock);
    enabled = s_status.agc_enabled;
    portEXIT_CRITICAL(&s_status_lock);

    return enabled;
}

uint32_t app_state_agc_target_q8(void)
{
    uint32_t target_q8 = AGC_DEFAULT_TARGET;

    portENTER_CRITICAL(&s_status_lock);
    target_q8 = s_status.agc_target_q8;
    portEXIT_CRITICAL(&s_status_lock);

    return target_q8;
}

uint32_t app_state_audio_slice_seconds(void)
{
    uint32_t slice_seconds = CONFIG_STORE_RECORD_SLICE_SECONDS_DEFAULT;

    portENTER_CRITICAL(&s_status_lock);
    slice_seconds = s_status.audio_slice_seconds;
    portEXIT_CRITICAL(&s_status_lock);

    return slice_seconds;
}

void app_state_get_wifi_sta_ssid(char *ssid, size_t size)
{
    if (!ssid || size == 0) {
        return;
    }

    portENTER_CRITICAL(&s_status_lock);
    strlcpy(ssid, s_status.wifi_sta_ssid, size);
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_get_rtc_snapshot(bool *ready, bool *valid, struct tm *time,
                                echo_time_source_t *source)
{
    portENTER_CRITICAL(&s_status_lock);
    if (ready) {
        *ready = s_status.rtc_ready;
    }
    if (valid) {
        *valid = s_status.rtc_valid;
    }
    if (time) {
        *time = s_status.rtc_time;
    }
    if (source) {
        *source = s_status.rtc_source;
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_usb(bool present)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.usb_present = present;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_cpu_freq(uint32_t freq_mhz)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.cpu_freq_mhz = freq_mhz;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_ble(bool ready, bool advertising, bool connected,
                          const char *device_name, const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.ble_ready = ready;
    s_status.ble_advertising = advertising;
    s_status.ble_connected = connected;
    strlcpy(s_status.ble_device_name, device_name ? device_name : "",
            sizeof(s_status.ble_device_name));
    if (last_error) {
        strlcpy(s_status.ble_last_error, last_error, sizeof(s_status.ble_last_error));
    } else {
        s_status.ble_last_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_wifi(bool ap_active, bool sta_configured, bool sta_connecting,
                           bool sta_connected, bool sntp_syncing, bool time_synced,
                           const char *ssid, const char *ip, const char *last_error,
                           bool ap_info_valid, int rssi_dbm, uint8_t channel)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.wifi_ap_active = ap_active;
    s_status.wifi_sta_configured = sta_configured;
    s_status.wifi_sta_connecting = sta_connecting;
    s_status.wifi_sta_connected = sta_connected;
    s_status.wifi_sntp_syncing = sntp_syncing;
    s_status.wifi_time_synced = time_synced;
    strlcpy(s_status.wifi_sta_ssid, ssid ? ssid : "", sizeof(s_status.wifi_sta_ssid));
    strlcpy(s_status.wifi_sta_ip, ip ? ip : "", sizeof(s_status.wifi_sta_ip));
    s_status.wifi_ap_info_valid = ap_info_valid;
    s_status.wifi_rssi_dbm = ap_info_valid ? rssi_dbm : 0;
    s_status.wifi_channel = ap_info_valid ? channel : 0;
    if (last_error) {
        strlcpy(s_status.wifi_last_error, last_error, sizeof(s_status.wifi_last_error));
    } else {
        s_status.wifi_last_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_rtc(bool ready, const struct tm *time, bool valid,
                          echo_time_source_t source, const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.rtc_ready = ready;
    s_status.rtc_valid = valid;
    s_status.rtc_source = source;
    if (time) {
        s_status.rtc_time = *time;
    }
    if (last_error) {
        strlcpy(s_status.rtc_last_error, last_error, sizeof(s_status.rtc_last_error));
    } else if (ready) {
        s_status.rtc_last_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_adc(int raw, bool voltage_valid, int adc_voltage_mv, int battery_voltage_mv)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.adc_valid = true;
    s_status.battery_valid = voltage_valid;
    s_status.adc_raw = raw;
    s_status.adc_voltage_mv = adc_voltage_mv;
    s_status.battery_voltage_mv = battery_voltage_mv;
    s_status.adc_sample_count++;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_battery_low(bool low)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.battery_low = low;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_request_sleep(const char *reason)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.sleep_pending = true;
    strlcpy(s_status.sleep_reason, reason ? reason : "", sizeof(s_status.sleep_reason));
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_clear_sleep_request(void)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.sleep_pending = false;
    s_status.sleep_reason[0] = '\0';
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_sd(bool inserted, bool mounted, const char *name, const char *type,
                         uint64_t capacity_mb, uint32_t sector_size, uint32_t bus_width,
                         uint32_t max_freq_khz, int real_freq_khz, const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.sd_inserted = inserted;
    s_status.sd_mounted = mounted;
    strlcpy(s_status.sd_card_name, name ? name : "", sizeof(s_status.sd_card_name));
    strlcpy(s_status.sd_card_type, type ? type : "", sizeof(s_status.sd_card_type));
    s_status.sd_capacity_mb = capacity_mb;
    if (!mounted) {
        s_status.sd_free_mb = 0;
        s_status.sd_test_ok = false;
        s_status.sd_recording_file_count = 0;
        s_status.file_ready_count = 0;
        s_status.file_partial_count = 0;
        s_status.file_last_error[0] = '\0';
    }
    s_status.sd_sector_size = sector_size;
    s_status.sd_bus_width = bus_width;
    s_status.sd_max_freq_khz = max_freq_khz;
    s_status.sd_real_freq_khz = real_freq_khz;
    strlcpy(s_status.sd_last_error, last_error ? last_error : "", sizeof(s_status.sd_last_error));
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_sd_filesystem(uint64_t free_mb, bool test_ok, uint32_t recording_file_count,
                                    const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.sd_free_mb = free_mb;
    s_status.sd_test_ok = test_ok;
    s_status.sd_recording_file_count = recording_file_count;
    if (last_error) {
        strlcpy(s_status.sd_last_error, last_error, sizeof(s_status.sd_last_error));
    } else if (s_status.sd_mounted) {
        s_status.sd_last_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_sd_inserted(bool inserted)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.sd_inserted = inserted;
    if (!inserted) {
        s_status.sd_mounted = false;
        s_status.sd_card_name[0] = '\0';
        s_status.sd_card_type[0] = '\0';
        s_status.sd_capacity_mb = 0;
        s_status.sd_free_mb = 0;
        s_status.sd_sector_size = 0;
        s_status.sd_bus_width = 0;
        s_status.sd_max_freq_khz = 0;
        s_status.sd_real_freq_khz = 0;
        s_status.sd_test_ok = false;
        s_status.sd_recording_file_count = 0;
        s_status.file_ready_count = 0;
        s_status.file_partial_count = 0;
        s_status.file_last_error[0] = '\0';
        strlcpy(s_status.sd_last_error, "not inserted", sizeof(s_status.sd_last_error));
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_file_state(uint32_t ready_count, uint32_t partial_count, const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.file_ready_count = ready_count;
    s_status.file_partial_count = partial_count;
    if (last_error) {
        strlcpy(s_status.file_last_error, last_error, sizeof(s_status.file_last_error));
    } else {
        s_status.file_last_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_config(bool ready, uint32_t sample_rate_hz,
                                   uint16_t bits_per_sample, uint16_t channels,
                                   const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_ready = ready;
    s_status.audio_sample_rate_hz = sample_rate_hz;
    s_status.audio_bits_per_sample = bits_per_sample;
    s_status.audio_channels = channels;
    if (!ready) {
        s_status.audio_peak_level = 0;
        s_status.audio_average_level = 0;
        s_status.audio_last_sync_uptime_ms = 0;
        s_status.audio_sound_detected = false;
    }
    if (last_error) {
        strlcpy(s_status.audio_last_error, last_error, sizeof(s_status.audio_last_error));
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_started(const char *file)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_recording = true;
    s_status.audio_recorded_bytes = 0;
    s_status.audio_clipped_samples = 0;
    s_status.audio_peak_level = 0;
    s_status.audio_average_level = 0;
    s_status.audio_last_sync_uptime_ms = 0;
    s_status.audio_sound_detected = false;
    s_status.audio_record_count++;
    strlcpy(s_status.audio_last_file, file ? file : "", sizeof(s_status.audio_last_file));
    s_status.audio_last_error[0] = '\0';
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_progress(uint64_t recorded_bytes, uint64_t clipped_samples,
                                     uint16_t peak_level, uint16_t average_level,
                                     bool sound_detected)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_recorded_bytes = recorded_bytes;
    s_status.audio_clipped_samples = clipped_samples;
    s_status.audio_peak_level = peak_level;
    s_status.audio_average_level = average_level;
    s_status.audio_sound_detected = sound_detected;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_stopped(uint64_t recorded_bytes, const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_recording = false;
    s_status.audio_recorded_bytes = recorded_bytes;
    s_status.audio_sound_detected = false;
    if (last_error) {
        strlcpy(s_status.audio_last_error, last_error, sizeof(s_status.audio_last_error));
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_last_file(const char *file)
{
    portENTER_CRITICAL(&s_status_lock);
    strlcpy(s_status.audio_last_file, file ? file : "", sizeof(s_status.audio_last_file));
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_gain(uint32_t gain_q8)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_gain_q8 = gain_q8;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_agc_gain(uint32_t agc_gain_q8)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_agc_gain_q8 = agc_gain_q8;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_agc_enabled(uint8_t agc_enabled)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.agc_enabled = agc_enabled;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_agc_target(uint32_t agc_target_q8)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.agc_target_q8 = agc_target_q8;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_slice_seconds(uint32_t slice_seconds)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_slice_seconds = slice_seconds;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_sync(uint64_t sync_uptime_ms)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_last_sync_uptime_ms = sync_uptime_ms;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_audio_error(const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.audio_recording = false;
    s_status.audio_sound_detected = false;
    strlcpy(s_status.audio_last_error, last_error ? last_error : "", sizeof(s_status.audio_last_error));
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_webdav_test(bool running, int http_code, const char *target,
                                  const char *result, const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.webdav_test_running = running;
    s_status.webdav_last_http_code = http_code;
    if (target) {
        strlcpy(s_status.webdav_last_target, target, sizeof(s_status.webdav_last_target));
    }
    if (result) {
        strlcpy(s_status.webdav_last_result, result, sizeof(s_status.webdav_last_result));
    }
    if (last_error) {
        strlcpy(s_status.webdav_last_error, last_error, sizeof(s_status.webdav_last_error));
    } else {
        s_status.webdav_last_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_webdav_transfer(uint64_t bytes_sent, uint64_t duration_ms,
                                      uint64_t sd_lock_wait_ms, uint64_t connect_ms,
                                      uint64_t send_ms, uint64_t response_ms,
                                      uint32_t write_calls, uint32_t slow_writes,
                                      uint64_t max_write_ms)
{
    uint32_t rate_bps = 0;
    uint64_t avg_write_ms = 0;

    if (duration_ms > 0) {
        uint64_t rate = (bytes_sent * 1000ULL) / duration_ms;
        rate_bps = rate > UINT32_MAX ? UINT32_MAX : (uint32_t)rate;
    }
    if (write_calls > 0) {
        avg_write_ms = send_ms / write_calls;
    }

    portENTER_CRITICAL(&s_status_lock);
    s_status.webdav_last_upload_bytes = bytes_sent;
    s_status.webdav_last_upload_duration_ms = duration_ms;
    s_status.webdav_last_upload_sd_lock_wait_ms = sd_lock_wait_ms;
    s_status.webdav_last_upload_connect_ms = connect_ms;
    s_status.webdav_last_upload_send_ms = send_ms;
    s_status.webdav_last_upload_response_ms = response_ms;
    s_status.webdav_last_upload_rate_bps = rate_bps;
    s_status.webdav_last_upload_write_calls = write_calls;
    s_status.webdav_last_upload_slow_writes = slow_writes;
    s_status.webdav_last_upload_avg_write_ms = avg_write_ms;
    s_status.webdav_last_upload_max_write_ms = max_write_ms;
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_webdav_auto(bool enabled, bool running, bool backlog_pending,
                                  const char *result, const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.webdav_auto_enabled = enabled;
    s_status.webdav_auto_running = running;
    s_status.webdav_backlog_pending = backlog_pending;
    if (result) {
        strlcpy(s_status.webdav_auto_last_result, result,
                sizeof(s_status.webdav_auto_last_result));
    }
    if (last_error) {
        strlcpy(s_status.webdav_auto_last_error, last_error,
                sizeof(s_status.webdav_auto_last_error));
    } else {
        s_status.webdav_auto_last_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

void app_state_update_webdav_delete(const char *target, const char *result,
                                    const char *last_error)
{
    portENTER_CRITICAL(&s_status_lock);
    if (target) {
        strlcpy(s_status.webdav_last_delete_target, target,
                sizeof(s_status.webdav_last_delete_target));
    }
    if (result) {
        strlcpy(s_status.webdav_last_delete_result, result,
                sizeof(s_status.webdav_last_delete_result));
    }
    if (last_error) {
        strlcpy(s_status.webdav_last_delete_error, last_error,
                sizeof(s_status.webdav_last_delete_error));
    } else {
        s_status.webdav_last_delete_error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_status_lock);
}

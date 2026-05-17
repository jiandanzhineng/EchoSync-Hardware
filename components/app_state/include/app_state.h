#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef enum {
    ECHO_TIME_SOURCE_INVALID = 0,
    ECHO_TIME_SOURCE_RTC,
    ECHO_TIME_SOURCE_COMPILE,
    ECHO_TIME_SOURCE_BLE,
    ECHO_TIME_SOURCE_SNTP,
} echo_time_source_t;

typedef struct {
    bool usb_present;
    bool ble_enabled;
    bool ble_ready;
    bool ble_advertising;
    bool ble_connected;
    char ble_device_name[33];
    char ble_last_error[48];
    bool wifi_enabled;
    bool wifi_ap_active;
    bool wifi_sta_configured;
    bool wifi_sta_connecting;
    bool wifi_sta_connected;
    bool wifi_sntp_syncing;
    bool wifi_time_synced;
    char wifi_sta_ssid[33];
    char wifi_sta_ip[16];
    char wifi_last_error[64];
    bool wifi_ap_info_valid;
    int wifi_rssi_dbm;
    uint8_t wifi_channel;
    bool rtc_ready;
    bool rtc_valid;
    echo_time_source_t rtc_source;
    struct tm rtc_time;
    char rtc_last_error[48];
    bool adc_enabled;
    bool adc_valid;
    bool battery_valid;
    int adc_raw;
    int adc_voltage_mv;
    int battery_voltage_mv;
    uint32_t adc_sample_count;
    bool battery_low;
    bool sleep_pending;
    char sleep_reason[48];
    bool sd_enabled;
    bool sd_inserted;
    bool sd_mounted;
    char sd_card_name[16];
    char sd_card_type[24];
    uint64_t sd_capacity_mb;
    uint64_t sd_free_mb;
    uint32_t sd_sector_size;
    uint32_t sd_bus_width;
    uint32_t sd_max_freq_khz;
    int sd_real_freq_khz;
    bool sd_test_ok;
    uint32_t sd_recording_file_count;
    char sd_last_error[48];
    uint32_t file_ready_count;
    uint32_t file_partial_count;
    char file_last_error[48];
    bool audio_enabled;
    bool audio_ready;
    bool audio_recording;
    uint32_t audio_sample_rate_hz;
    uint16_t audio_bits_per_sample;
    uint16_t audio_channels;
    uint32_t audio_gain_q8;
    uint32_t audio_agc_gain_q8;
    uint8_t agc_enabled;
    uint32_t agc_target_q8;
    uint32_t audio_slice_seconds;
    uint64_t audio_recorded_bytes;
    uint64_t audio_clipped_samples;
    uint16_t audio_peak_level;
    uint16_t audio_average_level;
    uint64_t audio_last_sync_uptime_ms;
    bool audio_sound_detected;
    uint32_t audio_record_count;
    char audio_last_file[64];
    char audio_last_error[64];
    bool webdav_test_running;
    bool webdav_auto_enabled;
    bool webdav_auto_running;
    bool webdav_backlog_pending;
    int webdav_last_http_code;
    char webdav_last_target[128];
    char webdav_last_result[64];
    char webdav_last_error[64];
    uint64_t webdav_last_upload_bytes;
    uint64_t webdav_last_upload_duration_ms;
    uint64_t webdav_last_upload_sd_lock_wait_ms;
    uint64_t webdav_last_upload_connect_ms;
    uint64_t webdav_last_upload_send_ms;
    uint64_t webdav_last_upload_response_ms;
    uint32_t webdav_last_upload_rate_bps;
    uint32_t webdav_last_upload_write_calls;
    uint32_t webdav_last_upload_slow_writes;
    uint64_t webdav_last_upload_avg_write_ms;
    uint64_t webdav_last_upload_max_write_ms;
    char webdav_auto_last_result[64];
    char webdav_auto_last_error[64];
    char webdav_last_delete_target[64];
    char webdav_last_delete_result[64];
    char webdav_last_delete_error[64];
    char chip_model[16];
    uint8_t chip_cores;
    uint16_t chip_revision;
    uint32_t chip_features;
    uint32_t flash_size_mb;
    bool psram_initialized;
    uint32_t psram_size_mb;
    uint32_t cpu_freq_mhz;
} echo_app_status_t;

void app_state_init(void);
void app_state_get(echo_app_status_t *out);
bool app_state_usb_present(void);
bool app_state_audio_ready(void);
bool app_state_sd_mounted(void);
bool app_state_wifi_sta_connected(void);
bool app_state_battery_low(void);
bool app_state_sleep_pending(void);
void app_state_clear_sleep_request(void);
uint32_t app_state_audio_gain_q8(void);
uint8_t app_state_agc_enabled(void);
uint32_t app_state_agc_target_q8(void);
uint32_t app_state_audio_slice_seconds(void);
void app_state_get_wifi_sta_ssid(char *ssid, size_t size);
void app_state_get_rtc_snapshot(bool *ready, bool *valid, struct tm *time,
                                echo_time_source_t *source);
const char *app_state_time_source_name(echo_time_source_t source);
void app_state_update_usb(bool present);
void app_state_update_cpu_freq(uint32_t freq_mhz);
void app_state_update_rtc(bool ready, const struct tm *time, bool valid,
                          echo_time_source_t source, const char *last_error);
void app_state_update_adc(int raw, bool voltage_valid, int adc_voltage_mv, int battery_voltage_mv);
void app_state_update_battery_low(bool low);
void app_state_request_sleep(const char *reason);
void app_state_clear_sleep_request(void);
void app_state_update_sd(bool inserted, bool mounted, const char *name, const char *type,
                         uint64_t capacity_mb, uint32_t sector_size, uint32_t bus_width,
                         uint32_t max_freq_khz, int real_freq_khz, const char *last_error);
void app_state_update_sd_filesystem(uint64_t free_mb, bool test_ok, uint32_t recording_file_count,
                                    const char *last_error);
void app_state_update_sd_inserted(bool inserted);
void app_state_update_file_state(uint32_t ready_count, uint32_t partial_count, const char *last_error);
    void app_state_update_audio_config(bool ready, uint32_t sample_rate_hz,
                                       uint16_t bits_per_sample, uint16_t channels,
                                       const char *last_error);
    void app_state_update_audio_started(const char *file);
    void app_state_update_audio_progress(uint64_t recorded_bytes, uint64_t clipped_samples,
                                         uint16_t peak_level, uint16_t average_level,
                                         bool sound_detected);
void app_state_update_audio_stopped(uint64_t recorded_bytes, const char *last_error);
void app_state_update_audio_last_file(const char *file);
void app_state_update_audio_error(const char *last_error);
void app_state_update_audio_gain(uint32_t gain_q8);
void app_state_update_agc_enabled(uint8_t agc_enabled);
void app_state_update_agc_target(uint32_t agc_target_q8);
void app_state_update_audio_slice_seconds(uint32_t slice_seconds);
void app_state_update_audio_sync(uint64_t sync_uptime_ms);
void app_state_update_agc_gain(uint32_t agc_gain_q8);
void app_state_update_webdav_test(bool running, int http_code, const char *target,
                                  const char *result, const char *last_error);
void app_state_update_webdav_transfer(uint64_t bytes_sent, uint64_t duration_ms,
                                      uint64_t sd_lock_wait_ms, uint64_t connect_ms,
                                      uint64_t send_ms, uint64_t response_ms,
                                      uint32_t write_calls, uint32_t slow_writes,
                                      uint64_t max_write_ms);
void app_state_update_webdav_auto(bool enabled, bool running, bool backlog_pending,
                                  const char *result, const char *last_error);
void app_state_update_webdav_delete(const char *target, const char *result,
                                    const char *last_error);
void app_state_update_ble(bool ready, bool advertising, bool connected,
                          const char *device_name, const char *last_error);
void app_state_update_wifi(bool ap_active, bool sta_configured, bool sta_connecting,
                           bool sta_connected, bool sntp_syncing, bool time_synced,
                           const char *ssid, const char *ip, const char *last_error,
                           bool ap_info_valid, int rssi_dbm, uint8_t channel);

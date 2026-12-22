#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define CONFIG_STORE_WIFI_SSID_MAX_LEN 33
#define CONFIG_STORE_WIFI_PASSWORD_MAX_LEN 65
#define CONFIG_STORE_WEBDAV_URL_MAX_LEN 256
#define CONFIG_STORE_WEBDAV_USERNAME_MAX_LEN 65
#define CONFIG_STORE_WEBDAV_PASSWORD_MAX_LEN 65
#define CONFIG_STORE_DEVICE_NAME_MAX_LEN 33
#define CONFIG_STORE_UPLOAD_DIR_MAX_LEN 128

#define CONFIG_STORE_RECORD_SLICE_SECONDS_DEFAULT 300U
#define CONFIG_STORE_RECORD_SLICE_SECONDS_MIN 60U
#define CONFIG_STORE_RECORD_SLICE_SECONDS_MAX 86400U
#define CONFIG_STORE_PCM_PROFILE_MIN 1U
#define CONFIG_STORE_PCM_PROFILE_MAX 6U
#define CONFIG_STORE_PCM_PROFILE_DEFAULT 6U

typedef struct {
    uint32_t version;
    char wifi_ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];
    char wifi_password[CONFIG_STORE_WIFI_PASSWORD_MAX_LEN];
    char webdav_url[CONFIG_STORE_WEBDAV_URL_MAX_LEN];
    char webdav_username[CONFIG_STORE_WEBDAV_USERNAME_MAX_LEN];
    char webdav_password[CONFIG_STORE_WEBDAV_PASSWORD_MAX_LEN];
    bool led_enabled;
    uint32_t record_slice_seconds;
    uint32_t audio_gain_q8;
    uint8_t agc_enabled;
    uint32_t agc_target_q8;
    char device_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
    char upload_dir[CONFIG_STORE_UPLOAD_DIR_MAX_LEN];
} echo_config_t;

esp_err_t config_store_init(void);
void config_store_get_defaults(echo_config_t *out);
esp_err_t config_store_load(echo_config_t *out);
esp_err_t config_store_save(const echo_config_t *config);
bool config_store_voice_only(void);
esp_err_t config_store_set_voice_only(bool enabled);
bool config_store_opus_enabled(void);
esp_err_t config_store_set_opus_enabled(bool enabled);
bool config_store_debug_mode(void);
esp_err_t config_store_set_debug_mode(bool enabled);
uint8_t config_store_pcm_profile(void);
esp_err_t config_store_set_pcm_profile(uint8_t profile);
esp_err_t config_store_set_audio_gain(uint32_t gain_q8);
esp_err_t config_store_set_agc_enabled(uint8_t agc_enabled);
esp_err_t config_store_set_agc_target(uint32_t agc_target_q8);
esp_err_t config_store_set_record_slice_seconds(uint32_t slice_seconds);
esp_err_t config_store_set_led_enabled(bool led_enabled);
esp_err_t config_store_set_device_name(const char *device_name);
esp_err_t config_store_set_wifi_ssid(const char *wifi_ssid);
esp_err_t config_store_set_wifi_password(const char *wifi_password);
esp_err_t config_store_set_webdav_url(const char *webdav_url);
esp_err_t config_store_set_webdav_username(const char *webdav_username);
esp_err_t config_store_set_webdav_password(const char *webdav_password);
esp_err_t config_store_set_upload_dir(const char *upload_dir);
bool config_store_is_audio_gain_allowed(uint32_t gain_q8);
bool config_store_is_agc_target_allowed(uint32_t agc_target_q8);
bool config_store_is_record_slice_seconds_allowed(uint32_t slice_seconds);
bool config_store_is_device_name_allowed(const char *device_name);
bool config_store_is_webdav_url_allowed(const char *webdav_url);
bool config_store_is_upload_dir_allowed(const char *upload_dir);

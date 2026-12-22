#include "config_store.h"

#include <ctype.h>
#include <stdatomic.h>
#include <string.h>

#include "board_config.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "ConfigStore";

#define CONFIG_STORE_VERSION 1U

#define CONFIG_NAMESPACE "echo_cfg"
#define KEY_VERSION "version"
#define KEY_WIFI_SSID "wifi_ssid"
#define KEY_WIFI_PASS "wifi_pass"
#define KEY_WEBDAV_URL "dav_url"
#define KEY_WEBDAV_USER "dav_user"
#define KEY_WEBDAV_PASS "dav_pass"
#define KEY_LED_ENABLED "led_en"
#define KEY_SLICE_SECONDS "slice_sec"
#define KEY_AUDIO_GAIN "gain_q8"
#define KEY_AGC_ENABLED "agc_en"
#define KEY_AGC_TARGET "agc_tgt"
#define KEY_DEVICE_NAME "dev_name"
#define KEY_UPLOAD_DIR "upl_dir"

bool config_store_is_audio_gain_allowed(uint32_t gain_q8)
{
    return gain_q8 == 256 || gain_q8 == 512 || gain_q8 == 1024 ||
           gain_q8 == 1536 || gain_q8 == 2048;
}

bool config_store_is_agc_target_allowed(uint32_t agc_target_q8)
{
    return agc_target_q8 == 4096 || agc_target_q8 == 8192 || agc_target_q8 == 16384;
}

bool config_store_is_record_slice_seconds_allowed(uint32_t slice_seconds)
{
    return slice_seconds >= CONFIG_STORE_RECORD_SLICE_SECONDS_MIN &&
           slice_seconds <= CONFIG_STORE_RECORD_SLICE_SECONDS_MAX;
}

bool config_store_is_device_name_allowed(const char *device_name)
{
    if (!device_name) {
        return false;
    }

    size_t len = strlen(device_name);
    if (len == 0 || len >= CONFIG_STORE_DEVICE_NAME_MAX_LEN) {
        return false;
    }

    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)device_name[i];
        if (!(isalnum(ch) || ch == '-' || ch == '_' || ch == '.')) {
            return false;
        }
    }

    return true;
}

bool config_store_is_webdav_url_allowed(const char *webdav_url)
{
    if (!webdav_url) {
        return false;
    }

    size_t len = strlen(webdav_url);
    if (len == 0) {
        return true;
    }
    if (len >= CONFIG_STORE_WEBDAV_URL_MAX_LEN) {
        return false;
    }

    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)webdav_url[i];
        if (isspace(ch)) {
            return false;
        }
    }

    if (strncmp(webdav_url, "http://", 7) == 0) {
        return len > 7;
    }
    if (strncmp(webdav_url, "https://", 8) == 0) {
        return len > 8;
    }

    return false;
}

bool config_store_is_upload_dir_allowed(const char *upload_dir)
{
    if (!upload_dir) {
        return false;
    }

    size_t len = strlen(upload_dir);
    if (len == 0 || len >= CONFIG_STORE_UPLOAD_DIR_MAX_LEN) {
        return false;
    }
    if (upload_dir[0] != '/') {
        return false;
    }

    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)upload_dir[i];
        if (!(isalnum(ch) || ch == '/' || ch == '-' || ch == '_' || ch == '.')) {
            return false;
        }
    }

    return true;
}

void config_store_get_defaults(echo_config_t *out)
{
    if (!out) {
        return;
    }

    memset(out, 0, sizeof(*out));
    out->version = CONFIG_STORE_VERSION;
    out->led_enabled = true;
    out->record_slice_seconds = CONFIG_STORE_RECORD_SLICE_SECONDS_DEFAULT;
    out->audio_gain_q8 = AUDIO_GAIN_DEFAULT_Q8;
    out->agc_enabled = AGC_DEFAULT_ENABLED;
    out->agc_target_q8 = AGC_DEFAULT_TARGET;
    strlcpy(out->device_name, "EchoSync", sizeof(out->device_name));
    strlcpy(out->upload_dir, "/", sizeof(out->upload_dir));
}

static void terminate_strings(echo_config_t *config)
{
    config->wifi_ssid[sizeof(config->wifi_ssid) - 1] = '\0';
    config->wifi_password[sizeof(config->wifi_password) - 1] = '\0';
    config->webdav_url[sizeof(config->webdav_url) - 1] = '\0';
    config->webdav_username[sizeof(config->webdav_username) - 1] = '\0';
    config->webdav_password[sizeof(config->webdav_password) - 1] = '\0';
    config->device_name[sizeof(config->device_name) - 1] = '\0';
    config->upload_dir[sizeof(config->upload_dir) - 1] = '\0';
}

static void sanitize_config(echo_config_t *config)
{
    echo_config_t defaults;
    config_store_get_defaults(&defaults);

    terminate_strings(config);
    config->version = CONFIG_STORE_VERSION;

    if (!config_store_is_audio_gain_allowed(config->audio_gain_q8)) {
        config->audio_gain_q8 = defaults.audio_gain_q8;
    }

    if (!config_store_is_agc_target_allowed(config->agc_target_q8)) {
        config->agc_target_q8 = defaults.agc_target_q8;
    }

    if (!config_store_is_record_slice_seconds_allowed(config->record_slice_seconds)) {
        config->record_slice_seconds = defaults.record_slice_seconds;
    }

    if (!config_store_is_device_name_allowed(config->device_name)) {
        strlcpy(config->device_name, defaults.device_name, sizeof(config->device_name));
    }

    if (config->upload_dir[0] == '\0') {
        strlcpy(config->upload_dir, defaults.upload_dir, sizeof(config->upload_dir));
    }
}

static esp_err_t load_string(nvs_handle_t handle, const char *key, char *value, size_t value_size)
{
    size_t required = value_size;
    esp_err_t err = nvs_get_str(handle, key, value, &required);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err == ESP_ERR_NVS_INVALID_LENGTH) {
        ESP_LOGW(TAG, "Stored value for key %s is too long, using default", key);
        return ESP_OK;
    }
    return err;
}

static esp_err_t load_u32(nvs_handle_t handle, const char *key, uint32_t *value)
{
    esp_err_t err = nvs_get_u32(handle, key, value);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

static esp_err_t load_u8(nvs_handle_t handle, const char *key, uint8_t *value)
{
    esp_err_t err = nvs_get_u8(handle, key, value);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

static esp_err_t open_config_rw(nvs_handle_t *handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }

    return nvs_open(CONFIG_NAMESPACE, NVS_READWRITE, handle);
}

static esp_err_t commit_handle(nvs_handle_t handle)
{
    return nvs_commit(handle);
}

static esp_err_t config_store_set_u32_key(const char *key, uint32_t value, const char *log_text)
{
    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(open_config_rw(&handle), TAG, "Failed to open config namespace");

    esp_err_t err = nvs_set_u32(handle, KEY_VERSION, CONFIG_STORE_VERSION);
    if (err == ESP_OK) {
        err = nvs_set_u32(handle, key, value);
    }
    if (err == ESP_OK) {
        err = commit_handle(handle);
    }

    nvs_close(handle);

    if (err == ESP_OK && log_text) {
        ESP_LOGI(TAG, "%s", log_text);
    }

    return err;
}

static esp_err_t config_store_set_u8_key(const char *key, uint8_t value, const char *log_text)
{
    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(open_config_rw(&handle), TAG, "Failed to open config namespace");

    esp_err_t err = nvs_set_u32(handle, KEY_VERSION, CONFIG_STORE_VERSION);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, key, value);
    }
    if (err == ESP_OK) {
        err = commit_handle(handle);
    }

    nvs_close(handle);

    if (err == ESP_OK && log_text) {
        ESP_LOGI(TAG, "%s", log_text);
    }

    return err;
}

static esp_err_t config_store_set_string_key(const char *key, const char *value, const char *log_text)
{
    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(open_config_rw(&handle), TAG, "Failed to open config namespace");

    esp_err_t err = nvs_set_u32(handle, KEY_VERSION, CONFIG_STORE_VERSION);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, key, value ? value : "");
    }
    if (err == ESP_OK) {
        err = commit_handle(handle);
    }

    nvs_close(handle);

    if (err == ESP_OK && log_text) {
        ESP_LOGI(TAG, "%s", log_text);
    }

    return err;
}

static atomic_bool s_voice_only;
static atomic_bool s_opus_enabled = true;
static atomic_bool s_debug_mode;

esp_err_t config_store_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase: %s", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "Failed to erase NVS");
        err = nvs_flash_init();
    }

    if (err == ESP_OK) {
        nvs_handle_t handle;
        uint8_t value = 0;
        if (nvs_open(CONFIG_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
            if (nvs_get_u8(handle, "voice_only", &value) == ESP_OK) atomic_store(&s_voice_only, value == 1);
            if (nvs_get_u8(handle, "opus_enabled", &value) == ESP_OK) atomic_store(&s_opus_enabled, value != 0);
            if (nvs_get_u8(handle, "debug_mode", &value) == ESP_OK) atomic_store(&s_debug_mode, value == 1);
            nvs_close(handle);
        }
        ESP_LOGI(TAG, "NVS initialized");
    }

    return err;
}

esp_err_t config_store_load(echo_config_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }

    config_store_get_defaults(out);

    nvs_handle_t handle;
    esp_err_t err = nvs_open(CONFIG_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No stored config found, using defaults");
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(err, TAG, "Failed to open config namespace");

    uint8_t led_enabled = out->led_enabled ? 1 : 0;
    esp_err_t first_error = ESP_OK;

    if ((err = load_u32(handle, KEY_VERSION, &out->version)) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_string(handle, KEY_WIFI_SSID, out->wifi_ssid, sizeof(out->wifi_ssid))) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_string(handle, KEY_WIFI_PASS, out->wifi_password, sizeof(out->wifi_password))) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_string(handle, KEY_WEBDAV_URL, out->webdav_url, sizeof(out->webdav_url))) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_string(handle, KEY_WEBDAV_USER, out->webdav_username, sizeof(out->webdav_username))) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_string(handle, KEY_WEBDAV_PASS, out->webdav_password, sizeof(out->webdav_password))) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_u8(handle, KEY_LED_ENABLED, &led_enabled)) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_u32(handle, KEY_SLICE_SECONDS, &out->record_slice_seconds)) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_u32(handle, KEY_AUDIO_GAIN, &out->audio_gain_q8)) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_u8(handle, KEY_AGC_ENABLED, &out->agc_enabled)) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_u32(handle, KEY_AGC_TARGET, &out->agc_target_q8)) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_string(handle, KEY_DEVICE_NAME, out->device_name, sizeof(out->device_name))) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }
    if ((err = load_string(handle, KEY_UPLOAD_DIR, out->upload_dir, sizeof(out->upload_dir))) != ESP_OK && first_error == ESP_OK) {
        first_error = err;
    }

    nvs_close(handle);

    out->led_enabled = led_enabled != 0;
    sanitize_config(out);

    if (first_error == ESP_OK) {
        // ESP_LOGI(TAG, "Config loaded");
    }

    return first_error;
}

esp_err_t config_store_save(const echo_config_t *config)
{
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }

    echo_config_t safe_config = *config;
    sanitize_config(&safe_config);

    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(nvs_open(CONFIG_NAMESPACE, NVS_READWRITE, &handle),
                        TAG, "Failed to open config namespace");

    esp_err_t err = nvs_set_u32(handle, KEY_VERSION, safe_config.version);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_WIFI_SSID, safe_config.wifi_ssid);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_WIFI_PASS, safe_config.wifi_password);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_WEBDAV_URL, safe_config.webdav_url);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_WEBDAV_USER, safe_config.webdav_username);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_WEBDAV_PASS, safe_config.webdav_password);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, KEY_LED_ENABLED, safe_config.led_enabled ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(handle, KEY_SLICE_SECONDS, safe_config.record_slice_seconds);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(handle, KEY_AUDIO_GAIN, safe_config.audio_gain_q8);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, KEY_AGC_ENABLED, safe_config.agc_enabled);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(handle, KEY_AGC_TARGET, safe_config.agc_target_q8);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_DEVICE_NAME, safe_config.device_name);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_UPLOAD_DIR, safe_config.upload_dir);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }

    nvs_close(handle);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Config saved");
    }

    return err;
}

bool config_store_voice_only(void) { return atomic_load(&s_voice_only); }

bool config_store_opus_enabled(void) { return atomic_load(&s_opus_enabled); }

esp_err_t config_store_set_opus_enabled(bool enabled)
{
    esp_err_t err = config_store_set_u8_key("opus_enabled", enabled, "Opus setting saved");
    if (err == ESP_OK) atomic_store(&s_opus_enabled, enabled);
    return err;
}

esp_err_t config_store_set_voice_only(bool enabled)
{
    esp_err_t err = config_store_set_u8_key("voice_only", enabled, "Voice-only setting saved");
    if (err == ESP_OK) atomic_store(&s_voice_only, enabled);
    return err;
}

bool config_store_debug_mode(void) { return atomic_load(&s_debug_mode); }

esp_err_t config_store_set_debug_mode(bool enabled)
{
    esp_err_t err = config_store_set_u8_key("debug_mode", enabled, "Debug mode setting saved");
    if (err == ESP_OK) atomic_store(&s_debug_mode, enabled);
    return err;
}

uint8_t config_store_pcm_profile(void)
{
    nvs_handle_t handle;
    uint8_t profile = CONFIG_STORE_PCM_PROFILE_DEFAULT;
    if (nvs_open(CONFIG_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_u8(handle, "pcm_profile", &profile) != ESP_OK) {
            profile = CONFIG_STORE_PCM_PROFILE_DEFAULT;
        }
        nvs_close(handle);
    }
    return profile >= CONFIG_STORE_PCM_PROFILE_MIN && profile <= CONFIG_STORE_PCM_PROFILE_MAX
               ? profile
               : CONFIG_STORE_PCM_PROFILE_DEFAULT;
}

esp_err_t config_store_set_pcm_profile(uint8_t profile)
{
    if (profile < CONFIG_STORE_PCM_PROFILE_MIN || profile > CONFIG_STORE_PCM_PROFILE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    return config_store_set_u8_key("pcm_profile", profile, "PCM profile saved");
}

esp_err_t config_store_set_audio_gain(uint32_t gain_q8)
{
    if (!config_store_is_audio_gain_allowed(gain_q8)) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_u32_key(KEY_AUDIO_GAIN, gain_q8, "Audio gain saved");
}

esp_err_t config_store_set_agc_enabled(uint8_t agc_enabled)
{
    return config_store_set_u8_key(KEY_AGC_ENABLED, agc_enabled ? 1 : 0, "AGC enabled saved");
}

esp_err_t config_store_set_agc_target(uint32_t agc_target_q8)
{
    if (!config_store_is_agc_target_allowed(agc_target_q8)) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_u32_key(KEY_AGC_TARGET, agc_target_q8, "AGC target saved");
}

esp_err_t config_store_set_record_slice_seconds(uint32_t slice_seconds)
{
    if (!config_store_is_record_slice_seconds_allowed(slice_seconds)) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_u32_key(KEY_SLICE_SECONDS, slice_seconds, "Record slice duration saved");
}

esp_err_t config_store_set_led_enabled(bool led_enabled)
{
    return config_store_set_u8_key(KEY_LED_ENABLED, led_enabled ? 1 : 0, "LED setting saved");
}

esp_err_t config_store_set_device_name(const char *device_name)
{
    if (!config_store_is_device_name_allowed(device_name)) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_string_key(KEY_DEVICE_NAME, device_name, "Device name saved");
}

esp_err_t config_store_set_wifi_ssid(const char *wifi_ssid)
{
    if (!wifi_ssid || strlen(wifi_ssid) >= CONFIG_STORE_WIFI_SSID_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(open_config_rw(&handle), TAG, "Failed to open config namespace");

    esp_err_t err = nvs_set_u32(handle, KEY_VERSION, CONFIG_STORE_VERSION);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_WIFI_SSID, wifi_ssid);
    }
    if (err == ESP_OK && wifi_ssid[0] == '\0') {
        err = nvs_set_str(handle, KEY_WIFI_PASS, "");
    }
    if (err == ESP_OK) {
        err = commit_handle(handle);
    }

    nvs_close(handle);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "WiFi SSID saved");
    }

    return err;
}

esp_err_t config_store_set_wifi_password(const char *wifi_password)
{
    if (!wifi_password || strlen(wifi_password) >= CONFIG_STORE_WIFI_PASSWORD_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_string_key(KEY_WIFI_PASS, wifi_password, "WiFi password saved");
}

esp_err_t config_store_set_webdav_url(const char *webdav_url)
{
    if (!config_store_is_webdav_url_allowed(webdav_url)) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_string_key(KEY_WEBDAV_URL, webdav_url, "WebDAV URL saved");
}

esp_err_t config_store_set_webdav_username(const char *webdav_username)
{
    if (!webdav_username || strlen(webdav_username) >= CONFIG_STORE_WEBDAV_USERNAME_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_string_key(KEY_WEBDAV_USER, webdav_username, "WebDAV username saved");
}

esp_err_t config_store_set_webdav_password(const char *webdav_password)
{
    if (!webdav_password || strlen(webdav_password) >= CONFIG_STORE_WEBDAV_PASSWORD_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_string_key(KEY_WEBDAV_PASS, webdav_password, "WebDAV password saved");
}

esp_err_t config_store_set_upload_dir(const char *upload_dir)
{
    if (!config_store_is_upload_dir_allowed(upload_dir)) {
        return ESP_ERR_INVALID_ARG;
    }

    return config_store_set_string_key(KEY_UPLOAD_DIR, upload_dir, "Upload directory saved");
}

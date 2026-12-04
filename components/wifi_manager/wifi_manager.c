#include "wifi_manager.h"

#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#include "app_state.h"
#include "board_config.h"
#include "config_store.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "rtc_pcf8563.h"

static const char *TAG = "WiFiManager";

#define WIFI_MANAGER_TASK_INTERVAL_MS 500
#define WIFI_MANAGER_BATTERY_TASK_INTERVAL_MS 2000
#define WIFI_MANAGER_RETRY_INTERVAL_MS 5000
#define WIFI_MANAGER_SNTP_SYNC_WAIT_MS 2000
#define WIFI_MANAGER_SNTP_RETRY_COUNT 10
#define WIFI_MANAGER_SNTP_RETRY_INTERVAL_MS 30000
#define WIFI_MANAGER_TASK_STACK_SIZE 6144
#define WIFI_MANAGER_SNTP_TASK_STACK_SIZE 4096
#define WIFI_MANAGER_STA_ONLY_EXPERIMENT 0
#define WIFI_MANAGER_BATTERY_DEBUG 0

static portMUX_TYPE s_wifi_lock = portMUX_INITIALIZER_UNLOCKED;
static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static bool s_wifi_started;
static bool s_ap_active;
static bool s_sta_configured;
static bool s_sta_connecting;
static bool s_sta_connected;
static bool s_sntp_syncing;
static bool s_sntp_worker_alive;
static bool s_time_synced;
static bool s_reload_requested;
static TickType_t s_next_retry_tick;
static TickType_t s_next_sntp_retry_tick;
static char s_sta_ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];
static char s_sta_ip[16];
static char s_last_error[64];

static void wifi_manager_publish_state(void)
{
    bool ap_active = false;
    bool sta_configured = false;
    bool sta_connecting = false;
    bool sta_connected = false;
    bool sntp_syncing = false;
    bool time_synced = false;
    bool ap_info_valid = false;
    char ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];
    char ip[16];
    char last_error[64];
    int rssi_dbm = 0;
    uint8_t channel = 0;

    portENTER_CRITICAL(&s_wifi_lock);
    ap_active = s_ap_active;
    sta_configured = s_sta_configured;
    sta_connecting = s_sta_connecting;
    sta_connected = s_sta_connected;
    sntp_syncing = s_sntp_syncing;
    time_synced = s_time_synced;
    strlcpy(ssid, s_sta_ssid, sizeof(ssid));
    strlcpy(ip, s_sta_ip, sizeof(ip));
    strlcpy(last_error, s_last_error, sizeof(last_error));
    portEXIT_CRITICAL(&s_wifi_lock);

    if (sta_connected) {
        wifi_ap_record_t ap_info = {0};
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            ap_info_valid = true;
            rssi_dbm = ap_info.rssi;
            channel = ap_info.primary;
        }
    }

    app_state_update_wifi(ap_active, sta_configured, sta_connecting,
                          sta_connected, sntp_syncing, time_synced,
                          ssid, ip, last_error[0] != '\0' ? last_error : NULL,
                          ap_info_valid, rssi_dbm, channel);
}

static void wifi_manager_set_error_locked(const char *last_error)
{
    strlcpy(s_last_error, last_error ? last_error : "", sizeof(s_last_error));
}

static bool wifi_manager_sta_only_mode_enabled(bool sta_configured)
{
    return WIFI_MANAGER_STA_ONLY_EXPERIMENT && sta_configured;
}

static bool wifi_manager_sta_runtime_active_locked(void)
{
    return s_wifi_started && (s_ap_active || s_sta_configured);
}

static void wifi_manager_set_config_snapshot(const echo_config_t *config)
{
    const bool sta_configured = config && config->wifi_ssid[0] != '\0';

    portENTER_CRITICAL(&s_wifi_lock);
    s_sta_configured = sta_configured;
    strlcpy(s_sta_ssid, sta_configured ? config->wifi_ssid : "", sizeof(s_sta_ssid));
    if (!sta_configured) {
        s_sta_connecting = false;
        s_sta_connected = false;
        s_sntp_syncing = false;
        s_time_synced = false;
        s_next_retry_tick = 0;
        s_next_sntp_retry_tick = 0;
        s_sta_ip[0] = '\0';
    }
    portEXIT_CRITICAL(&s_wifi_lock);
}

static bool wifi_manager_has_sta_credentials(const echo_config_t *config)
{
    return config && config->wifi_ssid[0] != '\0';
}

static const char *wifi_manager_disconnect_reason_text(wifi_err_reason_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
        return "authentication expired";
    case WIFI_REASON_ASSOC_EXPIRE:
        return "association expired";
    case WIFI_REASON_ASSOC_FAIL:
        return "association failed";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "handshake timeout";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "beacon timeout";
    case WIFI_REASON_NO_AP_FOUND:
        return "access point not found";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        return "ap found, security incompatible";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "ap below auth threshold";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "ap below rssi threshold";
    case WIFI_REASON_AUTH_FAIL:
        return "authentication failed";
    case WIFI_REASON_CONNECTION_FAIL:
        return "connection failed";
    default:
        return "disconnected";
    }
}

static void wifi_manager_finish_sntp_attempt(bool synced, const char *last_error)
{
    const TickType_t now = xTaskGetTickCount();

    portENTER_CRITICAL(&s_wifi_lock);
    s_sntp_syncing = false;
    s_time_synced = synced;
    if (synced) {
        s_next_sntp_retry_tick = 0;
        wifi_manager_set_error_locked(NULL);
    } else {
        if (wifi_manager_sta_runtime_active_locked() && s_sta_connected) {
            s_next_sntp_retry_tick = now + pdMS_TO_TICKS(WIFI_MANAGER_SNTP_RETRY_INTERVAL_MS);
        } else {
            s_next_sntp_retry_tick = 0;
        }
        wifi_manager_set_error_locked(last_error);
    }
    portEXIT_CRITICAL(&s_wifi_lock);

    wifi_manager_publish_state();
}

static void wifi_manager_start_sntp_task(void);

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)event_data;
        ESP_LOGI(TAG, "SoftAP station " MACSTR " joined, AID=%d", MAC2STR(event->mac), event->aid);
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)event_data;
        ESP_LOGI(TAG, "SoftAP station " MACSTR " left, AID=%d", MAC2STR(event->mac), event->aid);
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
        const TickType_t retry_tick =
            xTaskGetTickCount() + pdMS_TO_TICKS(WIFI_MANAGER_RETRY_INTERVAL_MS);
        const char *reason_text = wifi_manager_disconnect_reason_text(event->reason);
        char error_text[64];
        char ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];
        snprintf(error_text, sizeof(error_text), "sta disconnected: %s (%d)",
                 reason_text, event->reason);

        portENTER_CRITICAL(&s_wifi_lock);
        s_sta_connected = false;
        s_sta_connecting = false;
        s_sntp_syncing = false;
        s_time_synced = false;
        s_next_sntp_retry_tick = 0;
        s_sta_ip[0] = '\0';
        strlcpy(ssid, s_sta_ssid, sizeof(ssid));
        wifi_manager_set_error_locked(error_text);
        if (wifi_manager_sta_runtime_active_locked() && s_sta_configured) {
            s_next_retry_tick = retry_tick;
        } else {
            s_next_retry_tick = 0;
        }
        portEXIT_CRITICAL(&s_wifi_lock);

        ESP_LOGW(TAG, "STA disconnected from %s: %s (%d)",
                 ssid[0] != '\0' ? ssid : "<unset>",
                 reason_text,
                 event->reason);
        wifi_manager_publish_state();
        return;
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        char ip[16];
        char ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&event->ip_info.ip));

        portENTER_CRITICAL(&s_wifi_lock);
        s_sta_connected = true;
        s_sta_connecting = false;
        s_time_synced = false;
        s_next_retry_tick = 0;
        s_next_sntp_retry_tick = 0;
        strlcpy(s_sta_ip, ip, sizeof(s_sta_ip));
        strlcpy(ssid, s_sta_ssid, sizeof(ssid));
        wifi_manager_set_error_locked(NULL);
        portEXIT_CRITICAL(&s_wifi_lock);

        ESP_LOGI(TAG, "STA got IP %s on SSID %s",
                 ip,
                 ssid[0] != '\0' ? ssid : "<unset>");
        wifi_manager_publish_state();
        wifi_manager_start_sntp_task();
    }
}

static esp_err_t wifi_manager_try_connect(void)
{
    bool should_connect = false;
    char ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];

    portENTER_CRITICAL(&s_wifi_lock);
    should_connect = wifi_manager_sta_runtime_active_locked() &&
                     s_sta_configured &&
                     !s_sta_connecting &&
                     !s_sta_connected;
    if (should_connect) {
        s_sta_connecting = true;
        s_next_retry_tick = 0;
        strlcpy(ssid, s_sta_ssid, sizeof(ssid));
    }
    portEXIT_CRITICAL(&s_wifi_lock);

    if (!should_connect) {
        return ESP_OK;
    }

    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        char error_text[64];
        snprintf(error_text, sizeof(error_text), "connect start failed (%s)", esp_err_to_name(err));
        portENTER_CRITICAL(&s_wifi_lock);
        s_sta_connecting = false;
        wifi_manager_set_error_locked(error_text);
        s_next_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(WIFI_MANAGER_RETRY_INTERVAL_MS);
        portEXIT_CRITICAL(&s_wifi_lock);
        wifi_manager_publish_state();
        return err;
    }

    ESP_LOGI(TAG, "Trying STA connect to %s", ssid);
    wifi_manager_publish_state();
    return ESP_OK;
}

static bool wifi_manager_stop_runtime(void)
{

    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED && err != ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "Failed to disconnect STA: %s", esp_err_to_name(err));
    }

    err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STOPPED && err != ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "Failed to stop WiFi: %s", esp_err_to_name(err));
        return false;
    }

    portENTER_CRITICAL(&s_wifi_lock);
    s_wifi_started = false;
    s_ap_active = false;
    s_sta_connecting = false;
    s_sta_connected = false;
    s_sntp_syncing = false;
    s_time_synced = false;
    s_next_retry_tick = 0;
    s_next_sntp_retry_tick = 0;
    s_sta_ip[0] = '\0';
    wifi_manager_set_error_locked(NULL);
    portEXIT_CRITICAL(&s_wifi_lock);
    wifi_manager_publish_state();
    return true;
}

#if WIFI_MANAGER_BATTERY_DEBUG
static void wifi_manager_enter_battery_mode(void)
{

    if (s_wifi_started) {
        esp_err_t err = esp_wifi_disconnect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED && err != ESP_ERR_WIFI_CONN) {
            ESP_LOGW(TAG, "Failed to disconnect STA in battery mode: %s", esp_err_to_name(err));
        }

        err = esp_wifi_set_mode(WIFI_MODE_AP);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to switch to AP-only mode: %s", esp_err_to_name(err));
        }
    } else {
        wifi_config_t ap_config = {0};
        strlcpy((char *)ap_config.ap.ssid, WEB_AP_SSID, sizeof(ap_config.ap.ssid));
        strlcpy((char *)ap_config.ap.password, WEB_AP_PASSWORD, sizeof(ap_config.ap.password));
        ap_config.ap.ssid_len = strlen(WEB_AP_SSID);
        ap_config.ap.channel = WEB_AP_CHANNEL;
        ap_config.ap.max_connection = WEB_AP_MAX_CONN;
        ap_config.ap.authmode = strlen(WEB_AP_PASSWORD) == 0 ?
                                WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
        ap_config.ap.pmf_cfg.required = false;

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
        esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
        esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);

        ESP_LOGI(TAG, "SoftAP started (cold boot), SSID=%s, IP=192.168.4.1",
                 WEB_AP_SSID);
    }

    portENTER_CRITICAL(&s_wifi_lock);
    s_wifi_started = true;
    s_ap_active = true;
    s_sta_connecting = false;
    s_sta_connected = false;
    s_sntp_syncing = false;
    s_time_synced = false;
    s_next_retry_tick = 0;
    s_next_sntp_retry_tick = 0;
    s_sta_ip[0] = '\0';
    wifi_manager_set_error_locked(NULL);
    portEXIT_CRITICAL(&s_wifi_lock);
    wifi_manager_publish_state();

    ESP_LOGI(TAG, "Battery debug mode: SoftAP alive, STA/BLE off");
}
#endif

static esp_err_t wifi_manager_apply_config(bool usb_present)
{
    echo_config_t config;
    config_store_get_defaults(&config);
    esp_err_t load_err = config_store_load(&config);
    if (load_err != ESP_OK) {
        ESP_LOGW(TAG, "Applying WiFi config with fallback values: %s", esp_err_to_name(load_err));
    }

    wifi_manager_set_config_snapshot(&config);
    if (!usb_present) {
        wifi_manager_publish_state();
        return ESP_OK;
    }

    wifi_config_t ap_config = {0};
    strlcpy((char *)ap_config.ap.ssid, WEB_AP_SSID, sizeof(ap_config.ap.ssid));
    strlcpy((char *)ap_config.ap.password, WEB_AP_PASSWORD, sizeof(ap_config.ap.password));
    ap_config.ap.ssid_len = strlen(WEB_AP_SSID);
    ap_config.ap.channel = WEB_AP_CHANNEL;
    ap_config.ap.max_connection = WEB_AP_MAX_CONN;
    ap_config.ap.authmode = strlen(WEB_AP_PASSWORD) == 0 ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    ap_config.ap.pmf_cfg.required = false;

    const bool sta_configured = wifi_manager_has_sta_credentials(&config);
    wifi_mode_t mode = sta_configured ? WIFI_MODE_APSTA : WIFI_MODE_AP;

    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(TAG, "Disconnect before reconfigure returned: %s", esp_err_to_name(err));
    }
    const bool sta_only = wifi_manager_sta_only_mode_enabled(sta_configured);
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(sta_only ? WIFI_MODE_STA : mode), TAG, "Failed to set WiFi mode");
    if (!sta_only) {
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG, "Failed to configure SoftAP");
    }

    if (sta_configured) {
        wifi_config_t sta_config = {0};
        strlcpy((char *)sta_config.sta.ssid, config.wifi_ssid, sizeof(sta_config.sta.ssid));
        strlcpy((char *)sta_config.sta.password, config.wifi_password, sizeof(sta_config.sta.password));
        sta_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
        sta_config.sta.pmf_cfg.capable = true;
        sta_config.sta.pmf_cfg.required = false;
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta_config),
                            TAG, "Failed to configure STA");
    }

    portENTER_CRITICAL(&s_wifi_lock);
    s_sta_connecting = false;
    s_sta_connected = false;
    s_sntp_syncing = false;
    s_time_synced = false;
    s_sta_ip[0] = '\0';
    s_next_retry_tick = 0;
    s_next_sntp_retry_tick = 0;
    s_ap_active = !sta_only;
    wifi_manager_set_error_locked(NULL);
    portEXIT_CRITICAL(&s_wifi_lock);

    if (!s_wifi_started) {
        ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Failed to start WiFi");
        ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "Failed to disable WiFi power save");
        esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
        esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
        portENTER_CRITICAL(&s_wifi_lock);
        s_wifi_started = true;
        portEXIT_CRITICAL(&s_wifi_lock);
        ESP_LOGI(TAG, "WiFi power save disabled for upload throughput experiments");
        if (sta_only) {
            ESP_LOGI(TAG, "STA-only experiment enabled; SoftAP disabled and automatic upload remains autonomous");
        } else {
            ESP_LOGI(TAG, "SoftAP started, SSID=%s, password=%s, IP=192.168.4.1",
                     WEB_AP_SSID, WEB_AP_PASSWORD);
        }
    }

    wifi_manager_publish_state();

    if (sta_configured) {
        return wifi_manager_try_connect();
    }

    ESP_LOGI(TAG, "STA credentials are not configured; keeping debug SoftAP only");
    return ESP_OK;
}

static void wifi_manager_sntp_task(void *arg)
{
    (void)arg;

    const esp_sntp_config_t sntp_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t err = esp_netif_sntp_init(&sntp_config);
    if (err != ESP_OK) {
        wifi_manager_finish_sntp_attempt(false, "sntp init failed, retrying");
        portENTER_CRITICAL(&s_wifi_lock);
        s_sntp_worker_alive = false;
        portEXIT_CRITICAL(&s_wifi_lock);
        vTaskDelete(NULL);
        return;
    }

    int retry = 0;
    bool synced = false;
    while (retry < WIFI_MANAGER_SNTP_RETRY_COUNT) {
        if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(WIFI_MANAGER_SNTP_SYNC_WAIT_MS)) == ESP_OK) {
            synced = true;
            break;
        }
        retry++;
        bool sta_connected = false;
        bool sta_runtime_active = false;

        portENTER_CRITICAL(&s_wifi_lock);
        sta_connected = s_sta_connected;
        sta_runtime_active = wifi_manager_sta_runtime_active_locked();
        portEXIT_CRITICAL(&s_wifi_lock);

        if (!sta_runtime_active || !sta_connected) {
            break;
        }

        ESP_LOGI(TAG, "Waiting for SNTP sync... (%d/%d)", retry, WIFI_MANAGER_SNTP_RETRY_COUNT);
    }

    time_t now = 0;
    if (synced) {
        time(&now);
        err = rtc_pcf8563_set_unix_time(now, ECHO_TIME_SOURCE_SNTP);
        if (err == ESP_OK) {
            wifi_manager_finish_sntp_attempt(true, NULL);
            ESP_LOGI(TAG, "SNTP synchronized and RTC updated");
        } else {
            wifi_manager_finish_sntp_attempt(false, "rtc sync failed, retrying");
            ESP_LOGW(TAG, "SNTP synchronized but RTC update failed: %s", esp_err_to_name(err));
        }
    } else {
        wifi_manager_finish_sntp_attempt(false, "sntp timeout, retrying");
        ESP_LOGW(TAG, "SNTP did not provide a valid time; retry scheduled in %d s",
                 WIFI_MANAGER_SNTP_RETRY_INTERVAL_MS / 1000);
    }

    // Only the worker which owns the SNTP wait semaphore may release it.
    esp_netif_sntp_deinit();
    portENTER_CRITICAL(&s_wifi_lock);
    s_sntp_worker_alive = false;
    portEXIT_CRITICAL(&s_wifi_lock);
    vTaskDelete(NULL);
}

static void wifi_manager_start_sntp_task(void)
{
    bool can_start = false;

    portENTER_CRITICAL(&s_wifi_lock);
    if (s_sta_connected && !s_sntp_worker_alive && !s_time_synced) {
        s_sntp_worker_alive = true;
        s_sntp_syncing = true;
        s_time_synced = false;
        s_next_sntp_retry_tick = 0;
        can_start = true;
    }
    portEXIT_CRITICAL(&s_wifi_lock);

    if (!can_start) {
        return;
    }

    wifi_manager_publish_state();
    if (xTaskCreate(wifi_manager_sntp_task, "wifi_sntp", WIFI_MANAGER_SNTP_TASK_STACK_SIZE,
                    NULL, 4, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_wifi_lock);
        s_sntp_syncing = false;
        s_next_sntp_retry_tick =
            xTaskGetTickCount() + pdMS_TO_TICKS(WIFI_MANAGER_SNTP_RETRY_INTERVAL_MS);
        s_sntp_worker_alive = false;
        wifi_manager_set_error_locked("sntp task failed, retrying");
        portEXIT_CRITICAL(&s_wifi_lock);
        wifi_manager_publish_state();
        ESP_LOGE(TAG, "Failed to create SNTP task");
    }
}

// Only this task starts or stops Wi-Fi. The recorder waits for its acknowledgement.
static atomic_bool s_upload_allowed;
static atomic_bool s_quiet;
static _Atomic(TickType_t) s_last_progress;

void wifi_manager_note_transfer_progress(void)
{
    atomic_store(&s_last_progress, xTaskGetTickCount());
}

bool wifi_manager_upload_timed_out(void)
{
    return xTaskGetTickCount() - atomic_load(&s_last_progress) >= pdMS_TO_TICKS(45000);
}

void wifi_manager_allow_upload(bool allow)
{
    if (allow) wifi_manager_note_transfer_progress();
    atomic_store(&s_upload_allowed, allow);
}

bool wifi_manager_recording_quiet(void)
{
    if (config_store_debug_mode() && app_state_usb_present()) {
        return true;
    }
    return !atomic_load(&s_upload_allowed) && atomic_load(&s_quiet);
}

static void wifi_manager_task(void *arg)
{
    (void)arg;
    bool last_usb_present = false;
    bool battery_idle_synced = false;

    while (1) {
        bool usb_present = app_state_usb_present();
        bool keep_wifi_on = config_store_debug_mode() && usb_present;
        if (!keep_wifi_on && !atomic_load(&s_upload_allowed)) {
            if (!atomic_load(&s_quiet) && wifi_manager_stop_runtime()) {
                atomic_store(&s_quiet, true);
                ESP_LOGI(TAG, "WiFi off for PCM recording");
            }
            last_usb_present = false;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        atomic_store(&s_quiet, false);

        bool reload_requested = false;
        bool wifi_started = false;
        portENTER_CRITICAL(&s_wifi_lock);
        reload_requested = s_reload_requested;
        s_reload_requested = false;
        wifi_started = s_wifi_started;
        portEXIT_CRITICAL(&s_wifi_lock);

        if (!usb_present) {
#if WIFI_MANAGER_BATTERY_DEBUG
            if (last_usb_present || !wifi_started) {
                wifi_manager_enter_battery_mode();
            } else if (reload_requested) {
                wifi_manager_apply_config(false);
            }
#else
            if (last_usb_present || wifi_started) {
                ESP_LOGI(TAG, "USB absent, stopping WiFi runtime");
                wifi_manager_stop_runtime();
                battery_idle_synced = true;
            } else if (!battery_idle_synced || reload_requested) {
                wifi_manager_apply_config(false);
                battery_idle_synced = true;
            }
#endif
            last_usb_present = false;
            vTaskDelay(pdMS_TO_TICKS(WIFI_MANAGER_BATTERY_TASK_INTERVAL_MS));
            continue;
        }

        battery_idle_synced = false;
        if (!last_usb_present || reload_requested) {
            esp_err_t err = wifi_manager_apply_config(true);
            if (err != ESP_OK) {
                portENTER_CRITICAL(&s_wifi_lock);
                wifi_manager_set_error_locked("wifi apply failed");
                portEXIT_CRITICAL(&s_wifi_lock);
                wifi_manager_publish_state();
                ESP_LOGE(TAG, "Failed to apply WiFi config: %s", esp_err_to_name(err));
            }
            last_usb_present = true;
        } else {
            TickType_t now = xTaskGetTickCount();
            bool retry_due = false;
            bool sntp_retry_due = false;

            portENTER_CRITICAL(&s_wifi_lock);
            retry_due = s_next_retry_tick != 0 && now >= s_next_retry_tick;
            sntp_retry_due = s_next_sntp_retry_tick != 0 &&
                             now >= s_next_sntp_retry_tick &&
                             s_sta_connected && !s_sntp_syncing && !s_time_synced;
            if (sntp_retry_due) {
                s_next_sntp_retry_tick = 0;
            }
            portEXIT_CRITICAL(&s_wifi_lock);

            if (retry_due) {
                wifi_manager_try_connect();
            }
            if (sntp_retry_due) {
                ESP_LOGI(TAG, "Retrying SNTP synchronization");
                wifi_manager_start_sntp_task();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(WIFI_MANAGER_TASK_INTERVAL_MS));
    }
}

void wifi_manager_reload_from_store(void)
{
    portENTER_CRITICAL(&s_wifi_lock);
    s_reload_requested = true;
    portEXIT_CRITICAL(&s_wifi_lock);
}

void wifi_manager_start(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    (void)s_ap_netif;
    (void)s_sta_netif;

    wifi_init_config_t wifi_init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init_config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event_handler, NULL, NULL));

    echo_config_t config;
    config_store_get_defaults(&config);
    if (config_store_load(&config) != ESP_OK) {
        ESP_LOGW(TAG, "Using fallback WiFi config snapshot");
    }
    wifi_manager_set_config_snapshot(&config);
    wifi_manager_publish_state();

    if (xTaskCreate(wifi_manager_task, "wifi_manager", WIFI_MANAGER_TASK_STACK_SIZE,
                    NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create WiFi manager task");
    }
}

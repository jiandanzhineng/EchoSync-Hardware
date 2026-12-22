#include "ble_config.h"
#include "echo_ble_ota.h"
#include "ble_keepalive_policy.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_state.h"
#include "board_config.h"
#include "config_store.h"
#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_store.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "rtc_pcf8563.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "status_led.h"
#include "webdav_client.h"
#include "wifi_manager.h"

static const char *TAG = "BLEConfig";

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED

#define BLE_CONFIG_TASK_INTERVAL_MS 500
#define BLE_CONFIG_BATTERY_TASK_INTERVAL_MS 2000
#define BLE_CONFIG_CONTROL_TASK_STACK_SIZE 6144
#define BLE_CONFIG_STATUS_MAX_LEN 64
#define BLE_CONFIG_DEVICE_NAME_PREFIX "EchoSync"
#define BLE_CONFIG_DEVICE_NAME_ADV_LEN 20
#define BLE_CONFIG_DEVICE_NAME_SCAN_RSP_LEN 29

typedef enum {
    BLE_CFG_CHAR_DEVICE_NAME = 1,
    BLE_CFG_CHAR_AUDIO_GAIN,
    BLE_CFG_CHAR_AGC_ENABLED,
    BLE_CFG_CHAR_AGC_TARGET,
    BLE_CFG_CHAR_SLICE_SECONDS,
    BLE_CFG_CHAR_LED_ENABLED,
    BLE_CFG_CHAR_UNIX_TIME,
    BLE_CFG_CHAR_WIFI_SSID,
    BLE_CFG_CHAR_WIFI_PASSWORD,
    BLE_CFG_CHAR_WEBDAV_URL,
    BLE_CFG_CHAR_WEBDAV_USERNAME,
    BLE_CFG_CHAR_WEBDAV_PASSWORD,
    BLE_CFG_CHAR_WEBDAV_UPLOAD_DIR,
    BLE_CFG_CHAR_STATUS,
    BLE_CFG_CHAR_DEVICE_IP,
    BLE_CFG_CHAR_PCM_PROFILE,
    BLE_CFG_CHAR_VOICE_ONLY,
    BLE_CFG_CHAR_OPUS_ENABLED,
    BLE_CFG_CHAR_FIRMWARE_VERSION,
    BLE_CFG_CHAR_BATTERY,
} ble_cfg_char_id_t;

static const ble_uuid128_t s_ble_cfg_service_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x00, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_device_name_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x01, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_audio_gain_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x02, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_agc_enabled_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x0d, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_agc_target_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x0e, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_slice_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x03, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_led_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x04, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_unix_time_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x05, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_status_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x06, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_wifi_ssid_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x07, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_wifi_password_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x08, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_webdav_url_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x09, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_webdav_username_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x0a, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_webdav_password_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x0b, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_webdav_upload_dir_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x0c, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_voice_only_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x11, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_opus_enabled_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x12, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_firmware_version_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x13, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_battery_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x14, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_pcm_profile_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x10, 0x00, 0xcd, 0x10);
static const ble_uuid128_t s_ble_cfg_device_ip_uuid =
    BLE_UUID128_INIT(0x10, 0xae, 0x55, 0x7f, 0xf4, 0x42, 0x88, 0x91,
                     0x60, 0x4a, 0x31, 0x8a, 0x0f, 0x00, 0xcd, 0x10);

static portMUX_TYPE s_ble_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_stack_ready;
static bool s_host_synced;
static bool s_advertising;
static bool s_connected;
static bool s_adv_restart_pending;
static bool s_adv_battery_interval;
static bool s_boot_ready_valid;
static uint64_t s_boot_ready_ms;
static uint64_t s_last_activity_ms;
static uint64_t s_disconnect_grace_until_ms;
static bool s_suppress_disconnect_grace;
static uint8_t s_own_addr_type;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static char s_device_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN] = BLE_CONFIG_DEVICE_NAME_PREFIX;
static char s_last_error[48];
static char s_last_status[BLE_CONFIG_STATUS_MAX_LEN] = "waiting for host sync";

extern void ble_store_config_init(void);

static void ble_config_publish_state(void);
static int ble_config_gap_event(struct ble_gap_event *event, void *arg);

static uint64_t ble_config_now_ms(void)
{
    int64_t now_us = esp_timer_get_time();
    return now_us > 0 ? (uint64_t)(now_us / 1000LL) : 0ULL;
}

static void ble_config_touch_activity(void)
{
    uint64_t now_ms = ble_config_now_ms();
    portENTER_CRITICAL(&s_ble_lock);
    s_last_activity_ms = now_ms;
    portEXIT_CRITICAL(&s_ble_lock);
}

static void ble_config_set_status_locked(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(s_last_status, sizeof(s_last_status), fmt, args);
    va_end(args);
}

static void ble_config_set_error_locked(const char *last_error)
{
    strlcpy(s_last_error, last_error ? last_error : "", sizeof(s_last_error));
}

static void ble_config_copy_state(bool *ready, bool *advertising, bool *connected,
                                  uint16_t *conn_handle, char *device_name,
                                  size_t device_name_size, char *last_error,
                                  size_t last_error_size, bool *restart_pending)
{
    portENTER_CRITICAL(&s_ble_lock);
    if (ready) {
        *ready = s_stack_ready;
    }
    if (advertising) {
        *advertising = s_advertising;
    }
    if (connected) {
        *connected = s_connected;
    }
    if (conn_handle) {
        *conn_handle = s_conn_handle;
    }
    if (device_name && device_name_size > 0) {
        strlcpy(device_name, s_device_name, device_name_size);
    }
    if (last_error && last_error_size > 0) {
        strlcpy(last_error, s_last_error, last_error_size);
    }
    if (restart_pending) {
        *restart_pending = s_adv_restart_pending;
    }
    portEXIT_CRITICAL(&s_ble_lock);
}

static void ble_config_publish_state(void)
{
    bool ready = false;
    bool advertising = false;
    bool connected = false;
    char device_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
    char last_error[48];

    ble_config_copy_state(&ready, &advertising, &connected, NULL,
                          device_name, sizeof(device_name),
                          last_error, sizeof(last_error), NULL);
    app_state_update_ble(ready, advertising, connected, device_name,
                         last_error[0] != '\0' ? last_error : NULL);
}

static void ble_config_set_last_error(const char *last_error)
{
    portENTER_CRITICAL(&s_ble_lock);
    ble_config_set_error_locked(last_error);
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();
}

static void ble_config_build_device_name(char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }

    uint8_t mac[6] = {0};
    esp_err_t err = esp_read_mac(mac, ESP_MAC_BT);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read BT MAC (%s), falling back to WiFi STA MAC",
                 esp_err_to_name(err));
        err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    }

    if (err == ESP_OK) {
        snprintf(out, out_size, "%s-%02X%02X",
                 BLE_CONFIG_DEVICE_NAME_PREFIX, mac[4], mac[5]);
    } else {
        ESP_LOGW(TAG, "Failed to read fallback MAC (%s), using 0000 suffix",
                 esp_err_to_name(err));
        snprintf(out, out_size, "%s-0000", BLE_CONFIG_DEVICE_NAME_PREFIX);
    }
}

static void ble_config_set_device_name(const char *device_name)
{
    char resolved_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
    if (device_name && device_name[0] != '\0') {
        strlcpy(resolved_name, device_name, sizeof(resolved_name));
    } else {
        ble_config_build_device_name(resolved_name, sizeof(resolved_name));
    }

    portENTER_CRITICAL(&s_ble_lock);
    strlcpy(s_device_name, resolved_name, sizeof(s_device_name));
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();
}

static void ble_config_mark_adv_restart_needed(void)
{
    portENTER_CRITICAL(&s_ble_lock);
    s_adv_restart_pending = true;
    portEXIT_CRITICAL(&s_ble_lock);
}

static bool ble_config_trim_string(char *text)
{
    if (!text) {
        return false;
    }

    size_t len = strlen(text);
    while (len > 0 && isspace((unsigned char)text[len - 1])) {
        text[--len] = '\0';
    }

    size_t start = 0;
    while (text[start] != '\0' && isspace((unsigned char)text[start])) {
        start++;
    }

    if (start > 0) {
        memmove(text, text + start, strlen(text + start) + 1);
    }

    return text[0] != '\0';
}

static int ble_config_read_text(struct os_mbuf *om, char *out, size_t out_size)
{
    uint16_t out_len = 0;
    uint16_t om_len = OS_MBUF_PKTLEN(om);

    if (!out || out_size == 0 || om_len == 0 || om_len >= out_size) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    int rc = ble_hs_mbuf_to_flat(om, out, out_size - 1, &out_len);
    if (rc != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    out[out_len] = '\0';
    if (!ble_config_trim_string(out)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    return 0;
}

static int ble_config_read_optional_string(struct os_mbuf *om, char *out,
                                           size_t out_size, bool trim)
{
    uint16_t out_len = 0;
    uint16_t om_len = OS_MBUF_PKTLEN(om);

    if (!out || out_size == 0 || om_len >= out_size) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    int rc = ble_hs_mbuf_to_flat(om, out, out_size - 1, &out_len);
    if (rc != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    if (memchr(out, '\0', out_len) != NULL) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    out[out_len] = '\0';
    if (trim) ble_config_trim_string(out);
    return 0;
}

static int ble_config_read_optional_text(struct os_mbuf *om, char *out, size_t out_size)
{
    return ble_config_read_optional_string(om, out, out_size, true);
}

static int ble_config_append_text(struct os_mbuf *om, const char *text)
{
    size_t len = text ? strlen(text) : 0;
    return os_mbuf_append(om, text ? text : "", len) == 0 ?
           0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int ble_config_battery_percent_from_mv(int mv)
{
    static const struct {
        int mv;
        int pct;
    } k_lut[] = {
        { 4200, 100 },
        { 4100, 92 },
        { 4000, 82 },
        { 3900, 70 },
        { 3800, 56 },
        { 3700, 40 },
        { 3600, 24 },
        { 3500, 12 },
        { 3400, 5 },
        { 3300, 0 },
    };
    if (mv >= k_lut[0].mv) {
        return 100;
    }
    const size_t n = sizeof(k_lut) / sizeof(k_lut[0]);
    if (mv <= k_lut[n - 1].mv) {
        return 0;
    }
    for (size_t i = 0; i + 1 < n; i++) {
        if (mv >= k_lut[i + 1].mv) {
            int dv = k_lut[i].mv - k_lut[i + 1].mv;
            int dp = k_lut[i].pct - k_lut[i + 1].pct;
            return k_lut[i + 1].pct + ((mv - k_lut[i + 1].mv) * dp + dv / 2) / dv;
        }
    }
    return 0;
}

static int ble_config_start_advertising(bool use_battery_interval,
                                        ble_keepalive_mode_t mode,
                                        uint32_t remaining_ms)
{
    char device_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
    struct ble_hs_adv_fields adv_fields = {0};
    struct ble_hs_adv_fields rsp_fields = {0};
    struct ble_gap_adv_params adv_params = {0};

    ble_config_copy_state(NULL, NULL, NULL, NULL, device_name, sizeof(device_name), NULL, 0, NULL);

    adv_fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv_fields.tx_pwr_lvl_is_present = 1;
    adv_fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    adv_fields.name = (uint8_t *)device_name;
    adv_fields.name_len = strlen(device_name);
    if (adv_fields.name_len > BLE_CONFIG_DEVICE_NAME_ADV_LEN) {
        adv_fields.name_len = BLE_CONFIG_DEVICE_NAME_ADV_LEN;
    }
    adv_fields.name_is_complete = strlen(device_name) <= BLE_CONFIG_DEVICE_NAME_ADV_LEN;

    int rc = ble_gap_adv_set_fields(&adv_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to set BLE advertising fields: rc=%d", rc);
        ble_config_set_last_error("adv fields failed");
        return rc;
    }

    rsp_fields.name = (uint8_t *)device_name;
    rsp_fields.name_len = strlen(device_name);
    if (rsp_fields.name_len > BLE_CONFIG_DEVICE_NAME_SCAN_RSP_LEN) {
        rsp_fields.name_len = BLE_CONFIG_DEVICE_NAME_SCAN_RSP_LEN;
    }
    rsp_fields.name_is_complete = strlen(device_name) <= BLE_CONFIG_DEVICE_NAME_SCAN_RSP_LEN;
    rc = ble_gap_adv_rsp_set_fields(&rsp_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to set BLE scan response fields: rc=%d", rc);
        ble_config_set_last_error("scan rsp failed");
        return rc;
    }

    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    if (use_battery_interval) {
        adv_params.itvl_min = BLE_KEEPALIVE_BATTERY_ADV_ITVL_MIN;
        adv_params.itvl_max = BLE_KEEPALIVE_BATTERY_ADV_ITVL_MAX;
    } else {
        adv_params.itvl_min = BLE_GAP_ADV_FAST_INTERVAL1_MIN;
        adv_params.itvl_max = BLE_GAP_ADV_FAST_INTERVAL2_MIN;
    }

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &adv_params,
                           ble_config_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to start BLE advertising: rc=%d", rc);
        ble_config_set_last_error("adv start failed");
        return rc;
    }

    unsigned long remaining_s = (unsigned long)((remaining_ms + 999U) / 1000U);
    portENTER_CRITICAL(&s_ble_lock);
    s_advertising = true;
    s_adv_restart_pending = false;
    s_adv_battery_interval = use_battery_interval;
    ble_config_set_error_locked(NULL);
    if (mode == BLE_KEEPALIVE_MODE_BOOT_WINDOW) {
        ble_config_set_status_locked("boot window (%lus left)", remaining_s);
    } else if (mode == BLE_KEEPALIVE_MODE_DISCONNECT_GRACE) {
        ble_config_set_status_locked("disconnect grace (%lus left)", remaining_s);
    } else {
        ble_config_set_status_locked("advertising (usb) as %s", device_name);
    }
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();
    ESP_LOGI(TAG, "BLE advertising started as %s (mode=%s, interval=%s)",
             device_name,
             ble_keepalive_mode_name(mode),
             use_battery_interval ? "battery 100-150ms" : "usb fast");
    return 0;
}

static void ble_config_stop_advertising(void)
{
    int rc = ble_gap_adv_stop();
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "Failed to stop BLE advertising: rc=%d", rc);
    }

    portENTER_CRITICAL(&s_ble_lock);
    s_advertising = false;
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();
}

static int ble_config_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
        uint64_t now_ms = ble_config_now_ms();
        bool usb_present = app_state_usb_present();
        portENTER_CRITICAL(&s_ble_lock);
        s_advertising = false;
        if (event->connect.status == 0) {
            s_connected = true;
            s_conn_handle = event->connect.conn_handle;
            s_last_activity_ms = now_ms;
            s_disconnect_grace_until_ms = 0;
            s_suppress_disconnect_grace = false;
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked(usb_present ? "connected (usb)" : "battery connected");
        } else {
            s_connected = false;
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            ble_config_set_status_locked("connect failed (%d)", event->connect.status);
        }
        portEXIT_CRITICAL(&s_ble_lock);
        ble_config_publish_state();
        if (event->connect.status == 0) {
            ESP_LOGI(TAG, "BLE connected: conn=%u usb=%d",
                     event->connect.conn_handle, usb_present ? 1 : 0);
        }
        return 0;
    }

    case BLE_GAP_EVENT_DISCONNECT: {
        echo_ble_ota_disconnect(event->disconnect.conn.conn_handle);
        uint64_t now_ms = ble_config_now_ms();
        bool usb_present = app_state_usb_present();
        bool sleep_pending = app_state_sleep_pending();
        uint64_t grace_until = 0;

        portENTER_CRITICAL(&s_ble_lock);
        bool suppress_grace = s_suppress_disconnect_grace;
        s_suppress_disconnect_grace = false;
        s_connected = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_advertising = false;
        grace_until = ble_keepalive_compute_disconnect_grace_until(
            now_ms, usb_present, sleep_pending, suppress_grace);
        s_disconnect_grace_until_ms = grace_until;
        if (grace_until != 0) {
            ble_config_set_status_locked(
                "disconnect grace (%us)",
                (unsigned)(BLE_KEEPALIVE_DISCONNECT_GRACE_MS / 1000ULL));
        } else {
            ble_config_set_status_locked("disconnected (%d)", event->disconnect.reason);
        }
        portEXIT_CRITICAL(&s_ble_lock);
        ble_config_publish_state();
        ESP_LOGI(TAG, "BLE disconnected: reason=%d usb=%d sleep=%d grace=%s",
                 event->disconnect.reason, usb_present ? 1 : 0, sleep_pending ? 1 : 0,
                 grace_until != 0 ? "30s" : "none");
        return 0;
    }

    case BLE_GAP_EVENT_SUBSCRIBE:
        echo_ble_ota_subscribe(event->subscribe.conn_handle, event->subscribe.attr_handle,
                               event->subscribe.cur_notify);
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        portENTER_CRITICAL(&s_ble_lock);
        s_advertising = false;
        ble_config_set_status_locked("advertising stopped (%d)", event->adv_complete.reason);
        portEXIT_CRITICAL(&s_ble_lock);
        ble_config_publish_state();
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "BLE MTU updated: conn=%u mtu=%u",
                 event->mtu.conn_handle, event->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static int ble_config_access(uint16_t conn_handle, uint16_t attr_handle,
                             struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    const ble_cfg_char_id_t char_id = (ble_cfg_char_id_t)(intptr_t)arg;
    char text[BLE_CONFIG_STATUS_MAX_LEN];

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        ble_config_touch_activity();
        break;
    default:
        break;
    }

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR: {
        switch (char_id) {
        case BLE_CFG_CHAR_DEVICE_NAME: {
            char device_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
            ble_config_copy_state(NULL, NULL, NULL, NULL,
                                  device_name, sizeof(device_name), NULL, 0, NULL);
            return ble_config_append_text(ctxt->om, device_name);
        }
        case BLE_CFG_CHAR_AUDIO_GAIN:
            snprintf(text, sizeof(text), "%lu", (unsigned long)app_state_audio_gain_q8());
            return ble_config_append_text(ctxt->om, text);
        case BLE_CFG_CHAR_AGC_ENABLED:
            return ble_config_append_text(ctxt->om, app_state_agc_enabled() ? "1" : "0");
        case BLE_CFG_CHAR_AGC_TARGET:
            snprintf(text, sizeof(text), "%lu", (unsigned long)app_state_agc_target_q8());
            return ble_config_append_text(ctxt->om, text);
        case BLE_CFG_CHAR_SLICE_SECONDS:
            snprintf(text, sizeof(text), "%lu", (unsigned long)app_state_audio_slice_seconds());
            return ble_config_append_text(ctxt->om, text);
        case BLE_CFG_CHAR_LED_ENABLED:
            return ble_config_append_text(ctxt->om, status_led_is_enabled() ? "1" : "0");
        case BLE_CFG_CHAR_UNIX_TIME: {
            bool valid = false;
            time_t unix_time = 0;
            if (rtc_pcf8563_get_unix_time(&unix_time, &valid) != ESP_OK || !valid) {
                return ble_config_append_text(ctxt->om, "invalid");
            }
            snprintf(text, sizeof(text), "%" PRIi64, (int64_t)unix_time);
            return ble_config_append_text(ctxt->om, text);
        }
        case BLE_CFG_CHAR_WIFI_SSID: {
            char wifi_ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];
            app_state_get_wifi_sta_ssid(wifi_ssid, sizeof(wifi_ssid));
            return ble_config_append_text(ctxt->om, wifi_ssid);
        }
        case BLE_CFG_CHAR_WIFI_PASSWORD: {
            echo_config_t config;
            config_store_get_defaults(&config);
            config_store_load(&config);
            return ble_config_append_text(ctxt->om, config.wifi_password);
        }
        case BLE_CFG_CHAR_WEBDAV_URL: {
            echo_config_t config;
            config_store_get_defaults(&config);
            config_store_load(&config);
            return ble_config_append_text(ctxt->om, config.webdav_url);
        }
        case BLE_CFG_CHAR_WEBDAV_USERNAME: {
            echo_config_t config;
            config_store_get_defaults(&config);
            config_store_load(&config);
            return ble_config_append_text(ctxt->om, config.webdav_username);
        }
        case BLE_CFG_CHAR_WEBDAV_PASSWORD: {
            echo_config_t config;
            config_store_get_defaults(&config);
            config_store_load(&config);
            return ble_config_append_text(ctxt->om, config.webdav_password);
        }
        case BLE_CFG_CHAR_WEBDAV_UPLOAD_DIR: {
            echo_config_t config;
            config_store_get_defaults(&config);
            config_store_load(&config);
            return ble_config_append_text(ctxt->om, config.upload_dir);
        }
        case BLE_CFG_CHAR_VOICE_ONLY:
            return ble_config_append_text(ctxt->om, config_store_voice_only() ? "1" : "0");
        case BLE_CFG_CHAR_FIRMWARE_VERSION:
            return ble_config_append_text(ctxt->om, esp_app_get_description()->version);
        case BLE_CFG_CHAR_BATTERY: {
            echo_app_status_t status;
            app_state_get(&status);
            if (status.battery_valid) {
                int pct = ble_config_battery_percent_from_mv(status.battery_voltage_mv);
                snprintf(text, sizeof(text), "pct=%d|mv=%d|usb=%d|low=%d",
                         pct,
                         status.battery_voltage_mv,
                         status.usb_present ? 1 : 0,
                         status.battery_low ? 1 : 0);
            } else {
                snprintf(text, sizeof(text), "invalid|usb=%d|low=%d",
                         status.usb_present ? 1 : 0,
                         status.battery_low ? 1 : 0);
            }
            return ble_config_append_text(ctxt->om, text);
        }
        case BLE_CFG_CHAR_OPUS_ENABLED:
            return ble_config_append_text(ctxt->om, config_store_opus_enabled() ? "1" : "0");
        case BLE_CFG_CHAR_PCM_PROFILE:
            snprintf(text, sizeof(text), "%u", config_store_pcm_profile());
            return ble_config_append_text(ctxt->om, text);
        case BLE_CFG_CHAR_DEVICE_IP: {
            echo_app_status_t status;
            app_state_get(&status);
            if (status.wifi_sta_ip[0] != '\0') {
                return ble_config_append_text(ctxt->om, status.wifi_sta_ip);
            }
            return ble_config_append_text(ctxt->om, "0.0.0.0");
        }
        case BLE_CFG_CHAR_STATUS: {
            bool ready = false;
            bool advertising = false;
            bool connected = false;
            char last_error[48];
            char device_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
            char last_status[BLE_CONFIG_STATUS_MAX_LEN];

            portENTER_CRITICAL(&s_ble_lock);
            ready = s_stack_ready;
            advertising = s_advertising;
            connected = s_connected;
            strlcpy(device_name, s_device_name, sizeof(device_name));
            strlcpy(last_error, s_last_error, sizeof(last_error));
            strlcpy(last_status, s_last_status, sizeof(last_status));
            portEXIT_CRITICAL(&s_ble_lock);

            snprintf(text, sizeof(text), "%s | %s%s%s",
                     ready ? "ready" : "not-ready",
                     connected ? "connected" : (advertising ? "advertising" : "idle"),
                     device_name[0] != '\0' ? " | " : "",
                     device_name[0] != '\0' ? device_name : "");
            int rc = ble_config_append_text(ctxt->om, text);
            if (rc != 0) {
                return rc;
            }
            if (last_status[0] != '\0') {
                rc = ble_config_append_text(ctxt->om, " | ");
                if (rc != 0) {
                    return rc;
                }
                rc = ble_config_append_text(ctxt->om, last_status);
                if (rc != 0) {
                    return rc;
                }
            }
            if (last_error[0] != '\0') {
                rc = ble_config_append_text(ctxt->om, " | err:");
                if (rc != 0) {
                    return rc;
                }
                return ble_config_append_text(ctxt->om, last_error);
            }
            return 0;
        }
        default:
            return BLE_ATT_ERR_UNLIKELY;
        }
    }

    case BLE_GATT_ACCESS_OP_WRITE_CHR: {
        esp_err_t err = ESP_OK;
        int rc = 0;
        switch (char_id) {
        case BLE_CFG_CHAR_DEVICE_NAME:
            return BLE_ATT_ERR_WRITE_NOT_PERMITTED;

        case BLE_CFG_CHAR_VOICE_ONLY:
        case BLE_CFG_CHAR_OPUS_ENABLED:
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc || (text[0] != '0' && text[0] != '1') || text[1]) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            err = char_id == BLE_CFG_CHAR_VOICE_ONLY ? config_store_set_voice_only(text[0] == '1') :
                  config_store_set_opus_enabled(text[0] == '1');
            return err == ESP_OK ? 0 : BLE_ATT_ERR_UNLIKELY;
        case BLE_CFG_CHAR_PCM_PROFILE:
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc || text[0] < ('0' + CONFIG_STORE_PCM_PROFILE_MIN) ||
                text[0] > ('0' + CONFIG_STORE_PCM_PROFILE_MAX) || text[1] != 0) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            return config_store_set_pcm_profile(text[0] - '0') == ESP_OK ? 0 : BLE_ATT_ERR_UNLIKELY;
        case BLE_CFG_CHAR_AUDIO_GAIN: {
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc != 0) {
                return rc;
            }
            char *end = NULL;
            uint32_t gain_q8 = strtoul(text, &end, 10);
            if (!end || *end != '\0' || !config_store_is_audio_gain_allowed(gain_q8)) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            err = config_store_set_audio_gain(gain_q8);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            app_state_update_audio_gain(gain_q8);
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("audio gain saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated audio gain to %lu", (unsigned long)gain_q8);
            return 0;
        }

        case BLE_CFG_CHAR_AGC_ENABLED: {
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc != 0) {
                return rc;
            }
            uint8_t agc_enabled;
            if (strcmp(text, "1") == 0 || strcasecmp(text, "true") == 0 ||
                strcasecmp(text, "on") == 0) {
                agc_enabled = 1;
            } else if (strcmp(text, "0") == 0 || strcasecmp(text, "false") == 0 ||
                       strcasecmp(text, "off") == 0) {
                agc_enabled = 0;
            } else {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            err = config_store_set_agc_enabled(agc_enabled);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            app_state_update_agc_enabled(agc_enabled);
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("agc setting saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated AGC to %s", agc_enabled ? "on" : "off");
            return 0;
        }

        case BLE_CFG_CHAR_AGC_TARGET: {
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc != 0) {
                return rc;
            }
            char *end = NULL;
            uint32_t agc_target_q8 = strtoul(text, &end, 10);
            if (!end || *end != '\0' || !config_store_is_agc_target_allowed(agc_target_q8)) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            err = config_store_set_agc_target(agc_target_q8);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            app_state_update_agc_target(agc_target_q8);
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("agc target saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated AGC target to %lu", (unsigned long)agc_target_q8);
            return 0;
        }

        case BLE_CFG_CHAR_SLICE_SECONDS: {
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc != 0) {
                return rc;
            }
            char *end = NULL;
            uint32_t slice_seconds = strtoul(text, &end, 10);
            if (!end || *end != '\0' ||
                !config_store_is_record_slice_seconds_allowed(slice_seconds)) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            err = config_store_set_record_slice_seconds(slice_seconds);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            app_state_update_audio_slice_seconds(slice_seconds);
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("slice seconds saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated slice duration to %lu seconds",
                     (unsigned long)slice_seconds);
            return 0;
        }

        case BLE_CFG_CHAR_LED_ENABLED: {
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc != 0) {
                return rc;
            }
            bool led_enabled;
            if (strcmp(text, "1") == 0 || strcasecmp(text, "true") == 0 ||
                strcasecmp(text, "on") == 0) {
                led_enabled = true;
            } else if (strcmp(text, "0") == 0 || strcasecmp(text, "false") == 0 ||
                       strcasecmp(text, "off") == 0) {
                led_enabled = false;
            } else {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            err = config_store_set_led_enabled(led_enabled);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            status_led_set_enabled(led_enabled);
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("led setting saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated LED enable to %s", led_enabled ? "on" : "off");
            return 0;
        }

        case BLE_CFG_CHAR_UNIX_TIME: {
            rc = ble_config_read_text(ctxt->om, text, sizeof(text));
            if (rc != 0) {
                return rc;
            }
            char *end = NULL;
            int64_t unix_time = strtoll(text, &end, 10);
            if (!end || *end != '\0' || unix_time < 0) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            err = rtc_pcf8563_set_unix_time((time_t)unix_time, ECHO_TIME_SOURCE_BLE);
            if (err != ESP_OK) {
                ble_config_set_last_error("rtc update failed");
                return BLE_ATT_ERR_UNLIKELY;
            }
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("rtc updated from ble");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated RTC using unix time %" PRIi64, unix_time);
            return 0;
        }

        case BLE_CFG_CHAR_WIFI_SSID: {
            char wifi_ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN];
            rc = ble_config_read_optional_text(ctxt->om, wifi_ssid, sizeof(wifi_ssid));
            if (rc != 0) {
                return rc;
            }
            err = config_store_set_wifi_ssid(wifi_ssid);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            wifi_manager_reload_from_store();
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("wifi ssid saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated WiFi SSID to %s",
                     wifi_ssid[0] != '\0' ? wifi_ssid : "<cleared>");
            return 0;
        }

        case BLE_CFG_CHAR_WIFI_PASSWORD: {
            char wifi_password[CONFIG_STORE_WIFI_PASSWORD_MAX_LEN];
            rc = ble_config_read_optional_string(ctxt->om, wifi_password, sizeof(wifi_password), false);
            if (rc != 0) {
                return rc;
            }
            err = config_store_set_wifi_password(wifi_password);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            wifi_manager_reload_from_store();
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("wifi password saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated WiFi password (%s)",
                     wifi_password[0] != '\0' ? "configured" : "cleared");
            return 0;
        }

        case BLE_CFG_CHAR_WEBDAV_URL: {
            char webdav_url[CONFIG_STORE_WEBDAV_URL_MAX_LEN];
            rc = ble_config_read_optional_text(ctxt->om, webdav_url, sizeof(webdav_url));
            if (rc != 0) {
                return rc;
            }
            err = config_store_set_webdav_url(webdav_url);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            webdav_client_notify_config_changed();
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("webdav url saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated WebDAV URL to %s",
                     webdav_url[0] != '\0' ? webdav_url : "<cleared>");
            return 0;
        }

        case BLE_CFG_CHAR_WEBDAV_USERNAME: {
            char webdav_username[CONFIG_STORE_WEBDAV_USERNAME_MAX_LEN];
            rc = ble_config_read_optional_text(ctxt->om, webdav_username,
                                               sizeof(webdav_username));
            if (rc != 0) {
                return rc;
            }
            err = config_store_set_webdav_username(webdav_username);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            webdav_client_notify_config_changed();
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("webdav username saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated WebDAV username to %s",
                     webdav_username[0] != '\0' ? webdav_username : "<cleared>");
            return 0;
        }

        case BLE_CFG_CHAR_WEBDAV_PASSWORD: {
            char webdav_password[CONFIG_STORE_WEBDAV_PASSWORD_MAX_LEN];
            rc = ble_config_read_optional_text(ctxt->om, webdav_password,
                                               sizeof(webdav_password));
            if (rc != 0) {
                return rc;
            }
            err = config_store_set_webdav_password(webdav_password);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            webdav_client_notify_config_changed();
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("webdav password saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated WebDAV password (%s)",
                     webdav_password[0] != '\0' ? "configured" : "cleared");
            return 0;
        }

        case BLE_CFG_CHAR_WEBDAV_UPLOAD_DIR: {
            char upload_dir[CONFIG_STORE_UPLOAD_DIR_MAX_LEN];
            rc = ble_config_read_optional_text(ctxt->om, upload_dir, sizeof(upload_dir));
            if (rc != 0) {
                return rc;
            }
            if (upload_dir[0] == '\0') {
                strlcpy(upload_dir, "/", sizeof(upload_dir));
            }
            err = config_store_set_upload_dir(upload_dir);
            if (err != ESP_OK) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            webdav_client_notify_config_changed();
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_set_error_locked(NULL);
            ble_config_set_status_locked("upload dir saved");
            portEXIT_CRITICAL(&s_ble_lock);
            ble_config_publish_state();
            ESP_LOGI(TAG, "BLE updated WebDAV upload dir to %s", upload_dir);
            return 0;
        }

        case BLE_CFG_CHAR_STATUS:
        case BLE_CFG_CHAR_DEVICE_IP:
        default:
            return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
        }
    }

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static const struct ble_gatt_svc_def s_ble_cfg_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_ble_cfg_service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_ble_cfg_device_name_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_DEVICE_NAME,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &s_ble_cfg_audio_gain_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_AUDIO_GAIN,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_agc_enabled_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_AGC_ENABLED,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_agc_target_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_AGC_TARGET,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_slice_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_SLICE_SECONDS,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_led_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_LED_ENABLED,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_unix_time_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_UNIX_TIME,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_wifi_ssid_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_WIFI_SSID,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_wifi_password_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_WIFI_PASSWORD,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_webdav_url_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_WEBDAV_URL,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_webdav_username_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_WEBDAV_USERNAME,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_webdav_password_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_WEBDAV_PASSWORD,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_webdav_upload_dir_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_WEBDAV_UPLOAD_DIR,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_status_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_STATUS,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &s_voice_only_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_VOICE_ONLY,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_pcm_profile_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_PCM_PROFILE,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_opus_enabled_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_OPUS_ENABLED,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &s_ble_cfg_device_ip_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_DEVICE_IP,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &s_firmware_version_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_FIRMWARE_VERSION,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &s_battery_uuid.u,
                .access_cb = ble_config_access,
                .arg = (void *)(intptr_t)BLE_CFG_CHAR_BATTERY,
                .flags = BLE_GATT_CHR_F_READ,
            },
            { 0 }
        },
    },
    { 0 }
};

static void ble_config_on_reset(int reason)
{
    echo_ble_ota_disconnect(BLE_HS_CONN_HANDLE_NONE);
    ESP_LOGW(TAG, "NimBLE host reset: reason=%d", reason);
    portENTER_CRITICAL(&s_ble_lock);
    s_stack_ready = false;
    s_host_synced = false;
    s_advertising = false;
    s_connected = false;
    s_adv_battery_interval = false;
    s_suppress_disconnect_grace = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    ble_config_set_error_locked("host reset");
    ble_config_set_status_locked("host reset (%d)", reason);
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();
}

static void ble_config_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE address not available: rc=%d", rc);
        ble_config_set_last_error("addr unavailable");
        return;
    }

    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE address inference failed: rc=%d", rc);
        ble_config_set_last_error("addr infer failed");
        return;
    }

    uint64_t now_ms = ble_config_now_ms();
    portENTER_CRITICAL(&s_ble_lock);
    s_stack_ready = true;
    s_host_synced = true;
    if (!s_boot_ready_valid) {
        s_boot_ready_ms = now_ms;
        s_boot_ready_valid = true;
    }
    ble_config_set_error_locked(NULL);
    ble_config_set_status_locked("host synced");
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();
    ESP_LOGI(TAG, "NimBLE host synchronized (boot window %us)",
             (unsigned)(BLE_KEEPALIVE_BOOT_WINDOW_MS / 1000ULL));
}

static void ble_config_host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "NimBLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ble_config_apply_mode_status_locked(ble_keepalive_mode_t mode, uint32_t remaining_ms)
{
    unsigned long remaining_s = (unsigned long)((remaining_ms + 999U) / 1000U);
    switch (mode) {
    case BLE_KEEPALIVE_MODE_SLEEP_FORCED:
        ble_config_set_status_locked("sleep pending, ble stopped");
        break;
    case BLE_KEEPALIVE_MODE_USB:
        ble_config_set_status_locked(s_connected ? "connected (usb)" : "usb active");
        break;
    case BLE_KEEPALIVE_MODE_BOOT_WINDOW:
        ble_config_set_status_locked("boot window (%lus left)", remaining_s);
        break;
    case BLE_KEEPALIVE_MODE_BATTERY_CONNECTED:
        ble_config_set_status_locked("battery connected");
        break;
    case BLE_KEEPALIVE_MODE_DISCONNECT_GRACE:
        ble_config_set_status_locked("disconnect grace (%lus left)", remaining_s);
        break;
    case BLE_KEEPALIVE_MODE_IDLE_TIMEOUT:
        ble_config_set_status_locked("battery idle timeout, disconnecting");
        break;
    case BLE_KEEPALIVE_MODE_BATTERY_IDLE:
    default:
        ble_config_set_status_locked("battery idle, ble stopped");
        break;
    }
}

static void ble_config_control_task(void *arg)
{
    (void)arg;
    bool prev_usb_present = app_state_usb_present();
    bool has_prev_mode = false;
    ble_keepalive_mode_t prev_mode = BLE_KEEPALIVE_MODE_BATTERY_IDLE;

    while (1) {
        bool usb_present = app_state_usb_present();
        bool sleep_pending = app_state_sleep_pending();
        uint64_t now_ms = ble_config_now_ms();

        bool ready = false;
        bool advertising = false;
        bool connected = false;
        bool restart_pending = false;
        bool adv_battery_interval = false;
        bool boot_ready_valid = false;
        uint64_t boot_ready_ms = 0;
        uint64_t last_activity_ms = 0;
        uint64_t disconnect_grace_until_ms = 0;
        uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;

        portENTER_CRITICAL(&s_ble_lock);
        ready = s_stack_ready;
        advertising = s_advertising;
        connected = s_connected;
        restart_pending = s_adv_restart_pending;
        adv_battery_interval = s_adv_battery_interval;
        boot_ready_valid = s_boot_ready_valid;
        boot_ready_ms = s_boot_ready_ms;
        if (prev_usb_present && !usb_present && s_connected) {
            /* Start battery idle countdown from the moment USB is unplugged. */
            s_last_activity_ms = now_ms;
        }
        last_activity_ms = s_last_activity_ms;
        disconnect_grace_until_ms = s_disconnect_grace_until_ms;
        conn_handle = s_conn_handle;
        portEXIT_CRITICAL(&s_ble_lock);

        if (prev_usb_present && !usb_present && connected) {
            ESP_LOGI(TAG,
                     "USB removed while BLE connected; keeping link and starting %us idle timer",
                     (unsigned)(BLE_KEEPALIVE_IDLE_TIMEOUT_MS / 1000ULL));
        }
        prev_usb_present = usb_present;

        if (!ready) {
            has_prev_mode = false;
            ble_config_publish_state();
            vTaskDelay(pdMS_TO_TICKS(BLE_CONFIG_TASK_INTERVAL_MS));
            continue;
        }

        ble_keepalive_input_t policy_in = {
            .sleep_pending = sleep_pending,
            .usb_present = usb_present,
            .connected = connected,
            .now_ms = now_ms,
            .boot_ready_ms = boot_ready_ms,
            .boot_ready_valid = boot_ready_valid,
            .last_activity_ms = last_activity_ms,
            .disconnect_grace_until_ms = disconnect_grace_until_ms,
        };
        ble_keepalive_decision_t decision = ble_keepalive_evaluate(&policy_in);

        if (decision.clear_disconnect_grace) {
            portENTER_CRITICAL(&s_ble_lock);
            s_disconnect_grace_until_ms = 0;
            portEXIT_CRITICAL(&s_ble_lock);
        }

        if (!has_prev_mode || decision.mode != prev_mode) {
            portENTER_CRITICAL(&s_ble_lock);
            ble_config_apply_mode_status_locked(decision.mode, decision.remaining_ms);
            portEXIT_CRITICAL(&s_ble_lock);
            ESP_LOGI(TAG, "BLE keepalive mode -> %s (usb=%d, sleep=%d, conn=%d, adv=%d, rem=%lus)",
                     ble_keepalive_mode_name(decision.mode),
                     usb_present ? 1 : 0,
                     sleep_pending ? 1 : 0,
                     connected ? 1 : 0,
                     advertising ? 1 : 0,
                     (unsigned long)((decision.remaining_ms + 999U) / 1000U));
            prev_mode = decision.mode;
            has_prev_mode = true;
        }

        if (decision.should_disconnect && connected && conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            portENTER_CRITICAL(&s_ble_lock);
            /* Sleep-forced or idle-timeout disconnects must not open a 30s grace window. */
            s_suppress_disconnect_grace = true;
            s_disconnect_grace_until_ms = 0;
            ble_config_apply_mode_status_locked(decision.mode, decision.remaining_ms);
            portEXIT_CRITICAL(&s_ble_lock);

            ESP_LOGI(TAG, "Terminating BLE connection (mode=%s, conn=%u)",
                     ble_keepalive_mode_name(decision.mode), conn_handle);
            int rc = ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            if (rc != 0 && rc != BLE_HS_ENOTCONN) {
                ESP_LOGW(TAG, "Failed to terminate BLE connection: rc=%d", rc);
            }
        }

        if (!decision.should_advertise) {
            if (advertising) {
                ble_config_stop_advertising();
                advertising = false;
                portENTER_CRITICAL(&s_ble_lock);
                ble_config_apply_mode_status_locked(decision.mode, decision.remaining_ms);
                portEXIT_CRITICAL(&s_ble_lock);
                ESP_LOGI(TAG, "BLE advertising stopped (mode=%s)",
                         ble_keepalive_mode_name(decision.mode));
            }
        } else if (!connected) {
            if (advertising && (restart_pending ||
                                adv_battery_interval != decision.use_battery_adv_interval)) {
                ble_config_stop_advertising();
                advertising = false;
            }

            if (!advertising) {
                int rc = ble_config_start_advertising(decision.use_battery_adv_interval,
                                                      decision.mode,
                                                      decision.remaining_ms);
                if (rc != 0) {
                    portENTER_CRITICAL(&s_ble_lock);
                    ble_config_set_status_locked("advertise retry pending");
                    portEXIT_CRITICAL(&s_ble_lock);
                }
            }
        }

        ble_config_publish_state();
        if (decision.mode == BLE_KEEPALIVE_MODE_BATTERY_IDLE && !connected && !advertising) {
            vTaskDelay(pdMS_TO_TICKS(BLE_CONFIG_BATTERY_TASK_INTERVAL_MS));
        } else {
            vTaskDelay(pdMS_TO_TICKS(BLE_CONFIG_TASK_INTERVAL_MS));
        }
    }
}

static esp_err_t ble_config_init_stack(void)
{
    char resolved_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
    ble_config_build_device_name(resolved_name, sizeof(resolved_name));
    ble_config_set_device_name(resolved_name);

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NimBLE: %s", esp_err_to_name(err));
        ble_config_set_last_error("nimble init failed");
        return err;
    }

    ble_hs_cfg.reset_cb = ble_config_on_reset;
    ble_hs_cfg.sync_cb = ble_config_on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_svc_gap_device_name_set(resolved_name);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to set BLE device name: rc=%d", rc);
        ble_config_set_last_error("name set failed");
        return ESP_FAIL;
    }

    rc = ble_gatts_count_cfg(s_ble_cfg_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to count GATT services: rc=%d", rc);
        ble_config_set_last_error("gatt count failed");
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(s_ble_cfg_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to add GATT services: rc=%d", rc);
        ble_config_set_last_error("gatt add failed");
        return ESP_FAIL;
    }

    esp_err_t ota_err = echo_ble_ota_init();
    if (ota_err != ESP_OK) ESP_LOGW(TAG, "BLE OTA unavailable: %s", esp_err_to_name(ota_err));
    ble_store_config_init();
    nimble_port_freertos_init(ble_config_host_task);
    ESP_LOGI(TAG, "BLE config service initialized");
    return ESP_OK;
}

void ble_config_apply_device_name(const char *device_name)
{
    (void)device_name;

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    char resolved_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
    ble_config_build_device_name(resolved_name, sizeof(resolved_name));

    int rc = ble_svc_gap_device_name_set(resolved_name);
    if (rc != 0) {
        ESP_LOGW(TAG, "Failed to apply BLE device name at runtime: rc=%d", rc);
        ble_config_set_last_error("name apply failed");
        return;
    }

    ble_config_set_device_name(resolved_name);
    ble_config_mark_adv_restart_needed();
    portENTER_CRITICAL(&s_ble_lock);
    ble_config_set_error_locked(NULL);
    ble_config_set_status_locked("device name synced");
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();
#endif
}

void ble_config_start(void)
{
    char resolved_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN];
    ble_config_build_device_name(resolved_name, sizeof(resolved_name));

    portENTER_CRITICAL(&s_ble_lock);
    s_stack_ready = false;
    s_host_synced = false;
    s_advertising = false;
    s_connected = false;
    s_adv_restart_pending = false;
    s_adv_battery_interval = false;
    s_boot_ready_valid = false;
    s_boot_ready_ms = 0;
    s_last_activity_ms = 0;
    s_disconnect_grace_until_ms = 0;
    s_suppress_disconnect_grace = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    strlcpy(s_device_name, resolved_name, sizeof(s_device_name));
    ble_config_set_error_locked(NULL);
    ble_config_set_status_locked("initializing");
    portEXIT_CRITICAL(&s_ble_lock);
    ble_config_publish_state();

    esp_err_t err = ble_config_init_stack();
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_ble_lock);
        ble_config_set_status_locked("init failed");
        portEXIT_CRITICAL(&s_ble_lock);
        ble_config_publish_state();
        return;
    }

    if (xTaskCreate(ble_config_control_task, "ble_config", BLE_CONFIG_CONTROL_TASK_STACK_SIZE,
                    NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create BLE control task");
        ble_config_set_last_error("task create failed");
    }
}

#else

void ble_config_start(void)
{
    app_state_update_ble(false, false, false, "", "bt disabled");
    ESP_LOGI(TAG, "BLE config is disabled");
}

void ble_config_apply_device_name(const char *device_name)
{
    (void)device_name;
}

#endif

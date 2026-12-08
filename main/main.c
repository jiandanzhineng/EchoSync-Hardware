#include <inttypes.h>

#include "app_state.h"
#include "battery_adc.h"
#include "ble_config.h"
#include "config_store.h"
#include "file_state.h"
#include "i2s_audio.h"
#include "rtc_pcf8563.h"

#include "sd_card.h"
#include "status_led.h"
#include "usb_power.h"
#include "webdav_client.h"
#include "web_server.h"
#include "wifi_manager.h"

#include "board_config.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MAIN_LOOP_ACTIVE_INTERVAL_MS 250
#define MAIN_LOOP_BATTERY_INTERVAL_MS 2000

static const char *TAG = "Main";

static bool is_usb_present_now(void)
{
    return gpio_get_level(BOARD_USB_PRESENT_GPIO) == 1;
}

static void handle_sleep_request(void)
{
    static bool stop_requested = false;

    if (!app_state_sleep_pending()) {
        stop_requested = false;
        return;
    }

    if (app_state_usb_present()) {
        app_state_clear_sleep_request();
        i2s_audio_cancel_stop_for_sleep();
        stop_requested = false;
        return;
    }

    if (!stop_requested) {
        i2s_audio_request_stop_for_sleep();
        stop_requested = true;
    }
    if (!i2s_audio_is_stopped_for_sleep()) {
        return;
    }
    if (is_usb_present_now()) {
        app_state_update_usb(true);
        app_state_clear_sleep_request();
        i2s_audio_cancel_stop_for_sleep();
        stop_requested = false;
        return;
    }

    ESP_LOGW(TAG, "Entering deep sleep: low battery");
    esp_sleep_enable_ext0_wakeup(BOARD_USB_PRESENT_GPIO, 1);
    esp_deep_sleep_start();
}

// Confirm a pending image only after BLE and the audio path are up.
// A missing SD card or unavailable router does not make an image unhealthy.
static void check_ota_boot(void)
{
    static bool checked;
    static const esp_partition_t *pending;
    static TickType_t since;
    const TickType_t now = xTaskGetTickCount();
    if (!checked) {
        checked = true;
        esp_ota_img_states_t state;
        const esp_partition_t *running = esp_ota_get_running_partition();
        if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
            pending = running;
            since = now;
        }
    }
    if (!pending || now - since < pdMS_TO_TICKS(10000)) return;
    echo_app_status_t status;
    app_state_get(&status);
    if (status.ble_ready && status.audio_ready) {
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
            ESP_LOGI(TAG, "OTA boot confirmed: %s", pending->label);
            pending = NULL;
            return;
        }
    } else if (now - since < pdMS_TO_TICKS(90000)) {
        return;
    }
    ESP_LOGE(TAG, "OTA boot checks failed; rolling back from %s", pending->label);
    if (esp_ota_mark_app_invalid_rollback_and_reboot() != ESP_OK) esp_restart();
}

void app_main(void)
{
    app_state_init();

    ESP_ERROR_CHECK(config_store_init());
    echo_config_t config;
    config_store_get_defaults(&config);
    esp_err_t config_err = config_store_load(&config);
    app_state_update_audio_gain(config.audio_gain_q8);
    app_state_update_agc_enabled(config.agc_enabled);
    app_state_update_agc_target(config.agc_target_q8);
    app_state_update_audio_slice_seconds(config.record_slice_seconds);
    if (config_err == ESP_OK) {
        ESP_LOGI(TAG, "Configuration applied");
    } else {
        ESP_LOGW(TAG, "Failed to fully load configuration, using fallback values where needed: %s",
                  esp_err_to_name(config_err));
    }

    status_led_set_enabled(config.led_enabled);
    status_led_start();
    usb_power_start();
    ble_config_start();
    sd_card_start();

    file_state_start();
    battery_adc_start();
    rtc_pcf8563_start();
    i2s_audio_start();
    wifi_manager_start();
    webdav_client_start();
    web_server_start();

    ESP_LOGI(TAG, "EchoSync modules started");

    TickType_t next_summary_tick = xTaskGetTickCount() + pdMS_TO_TICKS(6000);
    while (1) {
        handle_sleep_request();
        check_ota_boot();

        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(now - next_summary_tick) >= 0) {
            echo_app_status_t st;
            app_state_get(&st);
            ESP_LOGI(TAG,
                     "Health: USB=%d CPU=%luMHz | Bat=%dmV(adc=%dmV,raw=%d,ok=%d,low=%d) | "
                     "RTC=%04d-%02d-%02d_%02d:%02d:%02d(rdy=%d,val=%d,src=%s) | "
                     "SD(ins=%d,mnt=%d,ok=%d,%s,%s,%" PRIu64 "/%" PRIu64 "MB,%lu-bit,%dkHz,files=%lu,err=%s) | "
                     "Audio(rdy=%d,rec=%d,bytes=%" PRIu64 ",peak=%u,avg=%u,snd=%d,file=%s,err=%s) | "
                     "BLE(rdy=%d,adv=%d,conn=%d) | WiFi(ap=%d,sta_cfg=%d,sta_conn=%d)",
                     st.usb_present, (unsigned long)st.cpu_freq_mhz,
                     st.battery_voltage_mv, st.adc_voltage_mv, st.adc_raw,
                     st.battery_valid, st.battery_low,
                     st.rtc_time.tm_year + 1900, st.rtc_time.tm_mon + 1, st.rtc_time.tm_mday,
                     st.rtc_time.tm_hour, st.rtc_time.tm_min, st.rtc_time.tm_sec,
                     st.rtc_ready, st.rtc_valid, app_state_time_source_name(st.rtc_source),
                     st.sd_inserted, st.sd_mounted, st.sd_test_ok,
                     st.sd_card_name, st.sd_card_type,
                     st.sd_free_mb, st.sd_capacity_mb,
                     (unsigned long)st.sd_bus_width, st.sd_real_freq_khz,
                     (unsigned long)st.sd_recording_file_count,
                     st.sd_last_error[0] ? st.sd_last_error : "-",
                     st.audio_ready, st.audio_recording,
                     st.audio_recorded_bytes,
                     (unsigned)st.audio_peak_level, (unsigned)st.audio_average_level,
                     st.audio_sound_detected,
                     st.audio_last_file[0] ? st.audio_last_file : "-",
                     st.audio_last_error[0] ? st.audio_last_error : "-",
                     st.ble_ready, st.ble_advertising, st.ble_connected,
                     st.wifi_ap_active, st.wifi_sta_configured, st.wifi_sta_connected);
            next_summary_tick = now + pdMS_TO_TICKS(60000);
        }

        const uint32_t loop_delay_ms = (app_state_usb_present() || app_state_sleep_pending()) ?
                                       MAIN_LOOP_ACTIVE_INTERVAL_MS :
                                       MAIN_LOOP_BATTERY_INTERVAL_MS;
        vTaskDelay(pdMS_TO_TICKS(loop_delay_ms));
    }
}

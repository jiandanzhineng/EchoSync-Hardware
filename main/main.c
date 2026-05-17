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
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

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

    while (1) {
        handle_sleep_request();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

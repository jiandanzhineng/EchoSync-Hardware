#include "status_led.h"

#include "app_state.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "StatusLED";
static portMUX_TYPE s_led_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_led_enabled = true;
static bool s_led_started = false;

static void status_led_write(bool on)
{
    int level = on ? 1 : 0;
#if defined(BOARD_LED_ACTIVE_LOW) && BOARD_LED_ACTIVE_LOW
    level = on ? 0 : 1;
#endif
    gpio_set_level(BOARD_BLINK_GPIO, level);
}

void status_led_set_enabled(bool enabled)
{
    bool started = false;

    portENTER_CRITICAL(&s_led_lock);
    s_led_enabled = enabled;
    started = s_led_started;
    portEXIT_CRITICAL(&s_led_lock);

    if (started && !enabled) {
        status_led_write(false);
    }
}

bool status_led_is_enabled(void)
{
    bool enabled = false;

    portENTER_CRITICAL(&s_led_lock);
    enabled = s_led_enabled;
    portEXIT_CRITICAL(&s_led_lock);

    return enabled;
}

static void status_led_task(void *arg)
{
    (void)arg;
    bool led_on = false;

    while (1) {
        echo_app_status_t status;
        bool enabled = status_led_is_enabled();

        if (!enabled) {
            status_led_write(false);
            led_on = false;
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        app_state_get(&status);

        if (status.battery_low) {
            status_led_write(true);
            led_on = true;
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        const bool busy = status.usb_present &&
                          (status.webdav_test_running || status.webdav_auto_running ||
                           status.wifi_sta_connecting || status.wifi_sntp_syncing);
        const bool slow_recording = status.audio_recording;
        const uint32_t delay_ms = busy ? BOARD_LED_BUSY_TOGGLE_MS :
                                  (slow_recording ? BOARD_LED_RECORDING_TOGGLE_MS :
                                   BOARD_LED_IDLE_TOGGLE_MS);

        status_led_write(led_on);
        led_on = !led_on;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

void status_led_start(void)
{
    ESP_LOGI(TAG, "Configuring LED GPIO");
    gpio_reset_pin(BOARD_BLINK_GPIO);
    gpio_set_direction(BOARD_BLINK_GPIO, GPIO_MODE_OUTPUT);

    portENTER_CRITICAL(&s_led_lock);
    s_led_started = true;
    portEXIT_CRITICAL(&s_led_lock);
    status_led_write(status_led_is_enabled());

    if (xTaskCreate(status_led_task, "status_led", 1024*3, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create status LED task");
    }
}

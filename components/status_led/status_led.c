#include "status_led.h"

#include "app_state.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define STATUS_LED_BOOT_TICKS pdMS_TO_TICKS(10000)

static const char *TAG = "StatusLED";
static portMUX_TYPE s_led_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_led_enabled = true;
static bool s_boot_active = true;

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
    portENTER_CRITICAL(&s_led_lock);
    s_led_enabled = enabled;
    if (!s_boot_active && !enabled) {
        status_led_write(false);
    }
    portEXIT_CRITICAL(&s_led_lock);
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
    const TickType_t start = xTaskGetTickCount();
    bool led_on = true;

    while (1) {
        echo_app_status_t status;
        app_state_get(&status);

        const bool busy = status.usb_present &&
                          (status.webdav_test_running || status.webdav_auto_running ||
                           status.wifi_sta_connecting || status.wifi_sntp_syncing);
        const uint32_t toggle_ms = busy ? BOARD_LED_BUSY_TOGGLE_MS :
                                   (status.audio_recording ? BOARD_LED_RECORDING_TOGGLE_MS :
                                    BOARD_LED_IDLE_TOGGLE_MS);
        TickType_t wake = xTaskGetTickCount();
        portENTER_CRITICAL(&s_led_lock);
        const bool boot_active = s_boot_active;
        const bool enabled = boot_active || s_led_enabled;
        status_led_write(enabled && (status.battery_low || led_on));
        portEXIT_CRITICAL(&s_led_lock);

        const bool blinking = enabled && !status.battery_low;
        led_on = !blinking || !led_on;
        TickType_t delay = pdMS_TO_TICKS(blinking ? toggle_ms : 250);
        // Check the setting at 10 s without shortening an enabled LED's blink.
        const TickType_t elapsed = wake - start;
        if (boot_active && elapsed + delay >= STATUS_LED_BOOT_TICKS) {
            if (elapsed < STATUS_LED_BOOT_TICKS) {
                const TickType_t remaining = STATUS_LED_BOOT_TICKS - elapsed;
                vTaskDelayUntil(&wake, remaining);
                delay -= remaining;
            }
            portENTER_CRITICAL(&s_led_lock);
            s_boot_active = false;
            if (!s_led_enabled) {
                status_led_write(false);
                delay = 0;
            }
            portEXIT_CRITICAL(&s_led_lock);
        }
        if (delay) {
            vTaskDelayUntil(&wake, delay);
        }
    }
}

void status_led_start(void)
{
    ESP_LOGI(TAG, "Configuring LED GPIO");
    gpio_reset_pin(BOARD_BLINK_GPIO);
    gpio_set_direction(BOARD_BLINK_GPIO, GPIO_MODE_OUTPUT);

    if (xTaskCreate(status_led_task, "status_led", 1024*3, NULL, 3, NULL) != pdPASS) {
        status_led_write(false);
        ESP_LOGE(TAG, "Failed to create status LED task");
    }
}

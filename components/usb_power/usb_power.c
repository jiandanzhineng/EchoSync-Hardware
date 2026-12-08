#include "usb_power.h"

#include <stdbool.h>

#include "app_state.h"
#include "board_config.h"
#include "config_store.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_private/esp_clk.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2s_audio.h"

#define USB_POWER_POLL_INTERVAL_MS 500

static const char *TAG = "USBPower";
static esp_pm_lock_handle_t s_pm_lock = NULL;
static bool s_pm_lock_held = false;
static bool s_last_usb = false;
static bool s_last_opus;

static bool is_usb_present(void)
{
    return gpio_get_level(BOARD_USB_PRESENT_GPIO) == 1;
}

static void apply_cpu_freq(bool usb, bool opus)
{
    if (!usb && s_pm_lock && s_pm_lock_held) {
        esp_pm_lock_release(s_pm_lock);
        s_pm_lock_held = false;
    }

    /* Allow the encoder to request 160 MHz on battery; otherwise keep the old 80 MHz cap. */
    esp_pm_config_t pm_config = {
        .max_freq_mhz = (usb || opus) ? CPU_FREQ_MAX_MHZ : CPU_FREQ_MIN_MHZ,
        .min_freq_mhz = CPU_FREQ_MIN_MHZ,
        .light_sleep_enable = false,
    };
    esp_err_t pm_err = esp_pm_configure(&pm_config);
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure(%s) failed: %s",
                 usb ? "usb" : "battery", esp_err_to_name(pm_err));
    }

    if (usb && s_pm_lock && !s_pm_lock_held) {
        if (esp_pm_lock_acquire(s_pm_lock) == ESP_OK) {
            s_pm_lock_held = true;
        }
    }

    uint32_t actual_mhz = (uint32_t)(esp_clk_cpu_freq() / 1000000U);
    app_state_update_cpu_freq(actual_mhz > 0 ? actual_mhz : (usb ? CPU_FREQ_MAX_MHZ : CPU_FREQ_MIN_MHZ));
}

static void usb_power_task(void *arg)
{
    (void)arg;

    while (1) {
        bool usb = is_usb_present();
        app_state_update_usb(usb);

        bool opus = config_store_opus_enabled() || i2s_audio_encoding_opus();
        if (usb != s_last_usb || opus != s_last_opus) {
            s_last_usb = usb;
            s_last_opus = opus;
            apply_cpu_freq(usb, opus);
            ESP_LOGI(TAG, "USB %s, CPU %lu MHz", usb ? "plugged" : "unplugged",
                     (unsigned long)(esp_clk_cpu_freq() / 1000000U));
        }

        vTaskDelay(pdMS_TO_TICKS(USB_POWER_POLL_INTERVAL_MS));
    }
}

void usb_power_start(void)
{
    ESP_LOGI(TAG, "Configuring USB detect GPIO");
    gpio_reset_pin(BOARD_USB_PRESENT_GPIO);
    gpio_set_direction(BOARD_USB_PRESENT_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BOARD_USB_PRESENT_GPIO, GPIO_FLOATING);

    esp_err_t lock_err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "usb_power", &s_pm_lock);
    if (lock_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_lock_create failed: %s", esp_err_to_name(lock_err));
    }

    s_last_usb = is_usb_present();
    app_state_update_usb(s_last_usb);
    s_last_opus = config_store_opus_enabled();
    apply_cpu_freq(s_last_usb, s_last_opus);
    ESP_LOGI(TAG, "PM initialized (%s): CPU %lu MHz",
             s_last_usb ? "USB" : "battery",
             (unsigned long)(esp_clk_cpu_freq() / 1000000U));

    if (xTaskCreate(usb_power_task, "usb_power", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create USB power task");
    }
}

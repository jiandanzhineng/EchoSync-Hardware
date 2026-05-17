#include "usb_power.h"

#include "app_state.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "USBPower";
static esp_pm_lock_handle_t s_pm_lock = NULL;
static bool s_last_usb = false;

static bool is_usb_present(void)
{
    return gpio_get_level(BOARD_USB_PRESENT_GPIO) == 1;
}

static void apply_cpu_freq_for_usb(bool usb)
{
    if (!s_pm_lock) {
        return;
    }

    if (usb) {
        esp_pm_lock_acquire(s_pm_lock);
    } else {
        esp_pm_lock_release(s_pm_lock);
    }

    app_state_update_cpu_freq(usb ? CPU_FREQ_MAX_MHZ : CPU_FREQ_MIN_MHZ);
}

static void usb_power_task(void *arg)
{
    (void)arg;

    while (1) {
        bool usb = is_usb_present();
        app_state_update_usb(usb);

        if (usb != s_last_usb) {
            s_last_usb = usb;
            apply_cpu_freq_for_usb(usb);
            ESP_LOGI(TAG, "USB %s, CPU %lu MHz", usb ? "plugged" : "unplugged",
                     (unsigned long)(usb ? CPU_FREQ_MAX_MHZ : CPU_FREQ_MIN_MHZ));
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void usb_power_start(void)
{
    ESP_LOGI(TAG, "Configuring USB detect GPIO");
    gpio_reset_pin(BOARD_USB_PRESENT_GPIO);
    gpio_set_direction(BOARD_USB_PRESENT_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BOARD_USB_PRESENT_GPIO, GPIO_FLOATING);

    esp_pm_config_t pm_config = {
        .max_freq_mhz = CPU_FREQ_MAX_MHZ,
        .min_freq_mhz = CPU_FREQ_MIN_MHZ,
        .light_sleep_enable = false,
    };
    esp_err_t pm_err = esp_pm_configure(&pm_config);
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure failed: %s, PM may not be enabled in sdkconfig",
                 esp_err_to_name(pm_err));
    } else {
        ESP_LOGI(TAG, "PM configured: %lu-%lu MHz",
                 (unsigned long)CPU_FREQ_MIN_MHZ, (unsigned long)CPU_FREQ_MAX_MHZ);
    }

    esp_err_t lock_err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "usb_power", &s_pm_lock);
    if (lock_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_lock_create failed: %s", esp_err_to_name(lock_err));
    }

    s_last_usb = is_usb_present();
    app_state_update_usb(s_last_usb);
    apply_cpu_freq_for_usb(s_last_usb);

    if (xTaskCreate(usb_power_task, "usb_power", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create USB power task");
    }
}

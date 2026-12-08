#include "sd_card.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_state.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "driver/sdmmc_defs.h"
#include "driver/sdmmc_host.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "SDCard";

#define SD_STATS_REFRESH_INTERVAL_MS 2000
#define SD_SCAN_INTERVAL_MS 10000
#define SD_SESSION_LOCK_TIMEOUT_MS 1000
#define SD_TEST_FILE_PATH SD_MOUNT_POINT "/SDTEST.TMP"

#if ECHO_FEATURE_SD_CARD
static sdmmc_card_t *s_sd_card;
static SemaphoreHandle_t s_sd_mutex;
static bool s_sd_inserted;
static bool s_sd_mounted;
static bool s_unmount_pending;
static bool s_sd_test_ok;
static uint32_t s_recording_file_count;
static uint64_t s_sd_free_mb;
static uint32_t s_active_sessions;

static bool is_sd_inserted_gpio(void)
{
    return gpio_get_level(SD_CD_GPIO) == 0;
}

static const char *sd_card_type_string(const sdmmc_card_t *card)
{
    if (card->is_sdio) {
        return "SDIO";
    }
    if (card->is_mmc) {
        return "MMC";
    }
    if ((card->ocr & SD_OCR_SDHC_CAP) == 0) {
        return "SDSC";
    }
#if defined(SD_OCR_S18_RA)
    if (card->ocr & SD_OCR_S18_RA) {
        return "SDHC/SDXC UHS-I";
    }
#endif

    return "SDHC/SDXC";
}

static uint32_t sd_card_bus_width(const sdmmc_card_t *card)
{
    return 1U << card->log_bus_width;
}

static void configure_sd_detect(void)
{
    ESP_LOGI(TAG, "Configuring SD card detect GPIO");
    gpio_reset_pin(SD_CD_GPIO);
    gpio_set_direction(SD_CD_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(SD_CD_GPIO, GPIO_FLOATING);
}

esp_err_t sd_card_lock(TickType_t timeout)
{
    if (!s_sd_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    return xSemaphoreTake(s_sd_mutex, timeout) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void sd_card_unlock(void)
{
    if (s_sd_mutex) {
        xSemaphoreGive(s_sd_mutex);
    }
}

bool sd_card_is_inserted(void)
{
    bool inserted = false;

    if (sd_card_lock(pdMS_TO_TICKS(SD_SESSION_LOCK_TIMEOUT_MS)) == ESP_OK) {
        inserted = s_sd_inserted;
        sd_card_unlock();
    }

    return inserted;
}

bool sd_card_is_mounted(void)
{
    bool mounted = false;

    if (sd_card_lock(pdMS_TO_TICKS(SD_SESSION_LOCK_TIMEOUT_MS)) == ESP_OK) {
        mounted = s_sd_mounted && !s_unmount_pending;
        sd_card_unlock();
    }

    return mounted;
}

esp_err_t sd_card_begin_session(TickType_t timeout)
{
    esp_err_t err = sd_card_lock(timeout);
    if (err != ESP_OK) {
        return err;
    }

    if (!s_sd_inserted || !s_sd_mounted || s_unmount_pending) {
        sd_card_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    s_active_sessions++;
    sd_card_unlock();
    return ESP_OK;
}

void sd_card_end_session(void)
{
    if (sd_card_lock(pdMS_TO_TICKS(SD_SESSION_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return;
    }

    if (s_active_sessions > 0) {
        s_active_sessions--;
    }

    sd_card_unlock();
}

static void clear_sd_filesystem_state_locked(const char *last_error)
{
    s_sd_free_mb = 0;
    s_sd_test_ok = false;
    s_recording_file_count = 0;
    app_state_update_sd_filesystem(s_sd_free_mb, s_sd_test_ok, s_recording_file_count, last_error);
}

static bool is_recording_name(const char *name)
{
    size_t len = strlen(name);

    if (len >= 4 && strcmp(name + len - 4, ".wav") == 0) {
        return true;
    }
    if (len > 9 && strncmp(name, "REC_", 4) == 0 && strcmp(name + len - 5, ".opus") == 0) return true;
    if (len >= 5 && strcmp(name + len - 5, ".part") == 0) {
        return true;
    }

    return false;
}

static esp_err_t refresh_free_space_locked(void)
{
    FATFS *fs = NULL;
    DWORD free_clusters = 0;
    FRESULT result = f_getfree("0:", &free_clusters, &fs);

    if (result != FR_OK || !fs || !s_sd_card) {
        ESP_LOGE(TAG, "Failed to query SD free space: result=%d", (int)result);
        return ESP_FAIL;
    }

    uint64_t free_sectors = (uint64_t)free_clusters * (uint64_t)fs->csize;
    uint64_t free_bytes = free_sectors * (uint64_t)s_sd_card->csd.sector_size;
    s_sd_free_mb = free_bytes / (1024 * 1024);
    return ESP_OK;
}

static esp_err_t run_sd_self_test_locked(void)
{
    static const char payload[] = "echosync sd test";
    char buffer[sizeof(payload)] = {0};
    FILE *file = fopen(SD_TEST_FILE_PATH, "wb");
    if (!file) {
        ESP_LOGE(TAG, "Failed to create SD self-test file: errno=%d", errno);
        return ESP_FAIL;
    }

    if (fwrite(payload, 1, sizeof(payload) - 1, file) != sizeof(payload) - 1 || fflush(file) != 0) {
        ESP_LOGE(TAG, "Failed to write SD self-test file");
        fclose(file);
        (void)remove(SD_TEST_FILE_PATH);
        return ESP_FAIL;
    }
    fclose(file);

    file = fopen(SD_TEST_FILE_PATH, "rb");
    if (!file) {
        ESP_LOGE(TAG, "Failed to reopen SD self-test file: errno=%d", errno);
        (void)remove(SD_TEST_FILE_PATH);
        return ESP_FAIL;
    }

    size_t read_count = fread(buffer, 1, sizeof(payload) - 1, file);
    fclose(file);

    if (remove(SD_TEST_FILE_PATH) != 0) {
        ESP_LOGW(TAG, "Failed to delete SD self-test file: errno=%d", errno);
    }

    if (read_count != sizeof(payload) - 1 || memcmp(buffer, payload, sizeof(payload) - 1) != 0) {
        ESP_LOGE(TAG, "SD self-test data mismatch");
        return ESP_FAIL;
    }

    return ESP_OK;
}

static esp_err_t scan_recordings_locked(uint32_t *recording_file_count)
{
    DIR *dir = opendir(SD_MOUNT_POINT);
    if (!dir) {
        ESP_LOGE(TAG, "Failed to open SD root for scan: errno=%d", errno);
        return ESP_FAIL;
    }

    uint32_t count = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (is_recording_name(entry->d_name)) {
            count++;
        }
    }

    closedir(dir);

    if (recording_file_count) {
        *recording_file_count = count;
    }
    return ESP_OK;
}

static void refresh_sd_filesystem_locked(bool run_self_test, bool scan_recordings)
{
    const char *last_error = NULL;

    if (!s_sd_mounted) {
        clear_sd_filesystem_state_locked("not mounted");
        return;
    }

    if (refresh_free_space_locked() != ESP_OK) {
        last_error = "free space unavailable";
    }

    if (run_self_test) {
        s_sd_test_ok = run_sd_self_test_locked() == ESP_OK;
        if (!s_sd_test_ok && !last_error) {
            last_error = "self-test failed";
        }
    }

    if (scan_recordings) {
        uint32_t count = 0;
        if (scan_recordings_locked(&count) == ESP_OK) {
            s_recording_file_count = count;
        } else if (!last_error) {
            last_error = "recording scan failed";
        }
    }

    app_state_update_sd_filesystem(s_sd_free_mb, s_sd_test_ok, s_recording_file_count, last_error);
}

static void unmount_sd_card_locked(const char *last_error)
{
    if (s_sd_mounted && s_sd_card) {
        ESP_LOGI(TAG, "Unmounting SD card");
        esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_sd_card);
    }

    s_sd_card = NULL;
    s_sd_mounted = false;
    s_unmount_pending = false;

    app_state_update_sd(s_sd_inserted, false, "", "", 0, 0, 0, 0, 0, last_error);
    clear_sd_filesystem_state_locked(last_error);
}

static esp_err_t mount_sd_card_locked(void)
{
    if (s_sd_mounted) {
        return ESP_OK;
    }

    if (!s_sd_inserted) {
        app_state_update_sd(false, false, "", "", 0, 0, 0, 0, 0, "not inserted");
        clear_sd_filesystem_state_locked("not inserted");
        return ESP_ERR_NOT_FOUND;
    }

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.clk = SD_CLK_GPIO;
    slot_config.cmd = SD_CMD_GPIO;
    slot_config.d0 = SD_D0_GPIO;
    slot_config.d1 = SD_D1_GPIO;
    slot_config.d2 = SD_D2_GPIO;
    slot_config.d3 = SD_D3_GPIO;
    slot_config.cd = SDMMC_SLOT_NO_CD;
    slot_config.wp = SDMMC_SLOT_NO_WP;
    slot_config.width = 4;
    slot_config.flags = 0;

    ESP_LOGI(TAG, "Mounting SD card: CLK=%d CMD=%d D0=%d D1=%d D2=%d D3=%d CD=%d",
             SD_CLK_GPIO, SD_CMD_GPIO, SD_D0_GPIO, SD_D1_GPIO, SD_D2_GPIO, SD_D3_GPIO, SD_CD_GPIO);

    esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot_config,
                                            &mount_config, &s_sd_card);
    if (err != ESP_OK) {
        s_sd_card = NULL;
        s_sd_mounted = false;
        s_unmount_pending = false;
        app_state_update_sd(true, false, "", "", 0, 0, 0, 0, 0, esp_err_to_name(err));
        clear_sd_filesystem_state_locked(esp_err_to_name(err));
        ESP_LOGE(TAG, "Failed to mount SD card: %s", esp_err_to_name(err));
        return err;
    }

    s_sd_mounted = true;
    s_unmount_pending = false;
    s_sd_test_ok = false;
    s_recording_file_count = 0;
    s_sd_free_mb = 0;

    const uint64_t capacity_mb =
        ((uint64_t)s_sd_card->csd.capacity) * s_sd_card->csd.sector_size / (1024 * 1024);
    const uint32_t bus_width = sd_card_bus_width(s_sd_card);

    app_state_update_sd(true, true, s_sd_card->cid.name, sd_card_type_string(s_sd_card),
                        capacity_mb, s_sd_card->csd.sector_size, bus_width,
                        s_sd_card->max_freq_khz, s_sd_card->real_freq_khz, "");

    refresh_sd_filesystem_locked(true, true);

    ESP_LOGI(TAG, "SD card mounted: name=%s type=%s size=%" PRIu64 " MB free=%" PRIu64
                  " MB files=%lu bus=%lu-bit freq=%d kHz",
             s_sd_card->cid.name,
             sd_card_type_string(s_sd_card),
             capacity_mb,
             s_sd_free_mb,
             (unsigned long)s_recording_file_count,
             (unsigned long)bus_width,
             s_sd_card->real_freq_khz);

    return ESP_OK;
}

static void service_sd_card(TickType_t now, TickType_t *last_mount_attempt_tick,
                            TickType_t *last_stats_refresh_tick, TickType_t *last_scan_tick)
{
    if (sd_card_lock(pdMS_TO_TICKS(SD_SESSION_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return;
    }

    s_sd_inserted = is_sd_inserted_gpio();

    if (!s_sd_inserted) {
        if (s_sd_mounted) {
            if (s_active_sessions == 0) {
                unmount_sd_card_locked("not inserted");
            } else {
                s_unmount_pending = true;
                app_state_update_sd(false, false, "", "", 0, 0, 0, 0, 0, "card removed while busy");
                clear_sd_filesystem_state_locked("card removed while busy");
            }
        } else {
            app_state_update_sd_inserted(false);
            clear_sd_filesystem_state_locked("not inserted");
        }
        *last_mount_attempt_tick = 0;
        sd_card_unlock();
        return;
    }

    app_state_update_sd_inserted(true);

    if (!s_sd_mounted) {
        if (*last_mount_attempt_tick == 0 ||
            now - *last_mount_attempt_tick >= pdMS_TO_TICKS(SD_MOUNT_RETRY_INTERVAL_MS)) {
            *last_mount_attempt_tick = now;
            (void)mount_sd_card_locked();
            *last_stats_refresh_tick = now;
            *last_scan_tick = now;
        }
        sd_card_unlock();
        return;
    }

    if (*last_stats_refresh_tick == 0 ||
        now - *last_stats_refresh_tick >= pdMS_TO_TICKS(SD_STATS_REFRESH_INTERVAL_MS)) {
        bool should_scan = s_active_sessions == 0 &&
                           (*last_scan_tick == 0 ||
                            now - *last_scan_tick >= pdMS_TO_TICKS(SD_SCAN_INTERVAL_MS));
        refresh_sd_filesystem_locked(false, should_scan);
        *last_stats_refresh_tick = now;
        if (should_scan) {
            *last_scan_tick = now;
        }
    }

    if (s_unmount_pending && s_active_sessions == 0) {
        unmount_sd_card_locked("not inserted");
    }

    sd_card_unlock();
}

static void sd_card_task(void *arg)
{
    (void)arg;
    configure_sd_detect();

    if (sd_card_lock(pdMS_TO_TICKS(SD_SESSION_LOCK_TIMEOUT_MS)) == ESP_OK) {
        s_sd_inserted = is_sd_inserted_gpio();
        app_state_update_sd_inserted(s_sd_inserted);
        (void)mount_sd_card_locked();
        sd_card_unlock();
    }

    TickType_t last_mount_attempt_tick = xTaskGetTickCount();
    TickType_t last_stats_refresh_tick = 0;
    TickType_t last_scan_tick = 0;

    while (1) {
        service_sd_card(xTaskGetTickCount(), &last_mount_attempt_tick,
                        &last_stats_refresh_tick, &last_scan_tick);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif

void sd_card_start(void)
{
#if ECHO_FEATURE_SD_CARD
    s_sd_mutex = xSemaphoreCreateMutex();
    if (!s_sd_mutex) {
        ESP_LOGE(TAG, "Failed to create SD card mutex");
        return;
    }

    if (xTaskCreate(sd_card_task, "sd_card", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create SD card task");
    }
#else
    ESP_LOGI(TAG, "SD card support is disabled");
#endif
}

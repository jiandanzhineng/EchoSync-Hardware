#include "file_state.h"

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "app_state.h"
#include "board_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rtc_pcf8563.h"
#include "sd_card.h"

static const char *TAG = "FileState";

#define FILE_STATE_SCAN_INTERVAL_MS 5000
#define FILE_STATE_SD_LOCK_TIMEOUT_MS 1000
#define FILE_STATE_PATH_MAX_LEN 64

#if !defined(CONFIG_FATFS_LFN_HEAP) && !defined(CONFIG_FATFS_LFN_STACK)
#error "EchoSync recording filenames require FatFs long filename support."
#endif

static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_recording_part_path[FILE_STATE_PATH_MAX_LEN];
static char s_recording_ready_path[FILE_STATE_PATH_MAX_LEN];
static char s_uploading_path[FILE_STATE_PATH_MAX_LEN];

static bool path_has_extension(const char *name, const char *ext)
{
    size_t name_len = strlen(name);
    size_t ext_len = strlen(ext);

    return name_len >= ext_len && strcmp(name + name_len - ext_len, ext) == 0;
}

static bool paths_equal(const char *lhs, const char *rhs)
{
    if (!lhs || !rhs) {
        return false;
    }

    return strcmp(lhs, rhs) == 0;
}

static bool path_is_older_than(const char *lhs, const char *rhs)
{
    if (!lhs || lhs[0] == '\0') {
        return false;
    }
    if (!rhs || rhs[0] == '\0') {
        return true;
    }

    return strcmp(lhs, rhs) < 0;
}

static void copy_state_paths(char *recording_part_path, size_t recording_part_path_size,
                             char *recording_ready_path, size_t recording_ready_path_size,
                             char *uploading_path, size_t uploading_path_size)
{
    portENTER_CRITICAL(&s_state_lock);
    if (recording_part_path && recording_part_path_size > 0) {
        strlcpy(recording_part_path, s_recording_part_path, recording_part_path_size);
    }
    if (recording_ready_path && recording_ready_path_size > 0) {
        strlcpy(recording_ready_path, s_recording_ready_path, recording_ready_path_size);
    }
    if (uploading_path && uploading_path_size > 0) {
        strlcpy(uploading_path, s_uploading_path, uploading_path_size);
    }
    portEXIT_CRITICAL(&s_state_lock);
}

static void set_recording_paths(const char *part_path, const char *ready_path)
{
    portENTER_CRITICAL(&s_state_lock);
    strlcpy(s_recording_part_path, part_path ? part_path : "", sizeof(s_recording_part_path));
    strlcpy(s_recording_ready_path, ready_path ? ready_path : "", sizeof(s_recording_ready_path));
    portEXIT_CRITICAL(&s_state_lock);
}

static void clear_recording_paths(void)
{
    portENTER_CRITICAL(&s_state_lock);
    s_recording_part_path[0] = '\0';
    s_recording_ready_path[0] = '\0';
    portEXIT_CRITICAL(&s_state_lock);
}

static void set_uploading_path(const char *ready_path)
{
    portENTER_CRITICAL(&s_state_lock);
    strlcpy(s_uploading_path, ready_path ? ready_path : "", sizeof(s_uploading_path));
    portEXIT_CRITICAL(&s_state_lock);
}

static void build_path(const char *stem, const char *extension, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }

    snprintf(out, out_size, "%s/%s%s", SD_MOUNT_POINT, stem, extension);
}

static void write_le16(uint8_t *dst, uint16_t value)
{
    dst[0] = value & 0xff;
    dst[1] = (value >> 8) & 0xff;
}

static void write_le32(uint8_t *dst, uint32_t value)
{
    dst[0] = value & 0xff;
    dst[1] = (value >> 8) & 0xff;
    dst[2] = (value >> 16) & 0xff;
    dst[3] = (value >> 24) & 0xff;
}

static bool build_entry_path(const char *name, char *out, size_t out_size)
{
    const size_t mount_len = sizeof(SD_MOUNT_POINT) - 1;
    const size_t name_len = name ? strlen(name) : 0;

    if (!name || !out || out_size == 0) {
        return false;
    }
    if (mount_len + 1 + name_len + 1 > out_size) {
        return false;
    }

    memcpy(out, SD_MOUNT_POINT, mount_len);
    out[mount_len] = '/';
    memcpy(out + mount_len + 1, name, name_len + 1);
    return true;
}

static bool path_exists_locked(const char *path)
{
    struct stat st = {0};
    return path && stat(path, &st) == 0;
}

static esp_err_t build_ready_path_from_part(const char *part_path, char *ready_path, size_t ready_path_size)
{
    const size_t part_ext_len = sizeof(".part") - 1;
    const size_t part_path_len = part_path ? strlen(part_path) : 0;

    if (!part_path || !ready_path || ready_path_size == 0 ||
        part_path_len <= part_ext_len ||
        strcmp(part_path + part_path_len - part_ext_len, ".part") != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t stem_len = part_path_len - part_ext_len;
    if (stem_len + sizeof(".wav") > ready_path_size) {
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(ready_path, part_path, stem_len);
    memcpy(ready_path + stem_len, ".wav", sizeof(".wav"));
    return ESP_OK;
}

static esp_err_t write_wav_header_file(FILE *file, uint64_t data_bytes)
{
    uint8_t header[44] = {0};
    const uint32_t data_size = data_bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)data_bytes;
    const uint32_t byte_rate =
        AUDIO_I2S_SAMPLE_RATE_HZ * AUDIO_WAV_CHANNELS * AUDIO_WAV_BITS_PER_SAMPLE / 8;
    const uint16_t block_align = AUDIO_WAV_CHANNELS * AUDIO_WAV_BITS_PER_SAMPLE / 8;

    memcpy(&header[0], "RIFF", 4);
    write_le32(&header[4], 36 + data_size);
    memcpy(&header[8], "WAVE", 4);
    memcpy(&header[12], "fmt ", 4);
    write_le32(&header[16], 16);
    write_le16(&header[20], 1);
    write_le16(&header[22], AUDIO_WAV_CHANNELS);
    write_le32(&header[24], AUDIO_I2S_SAMPLE_RATE_HZ);
    write_le32(&header[28], byte_rate);
    write_le16(&header[32], block_align);
    write_le16(&header[34], AUDIO_WAV_BITS_PER_SAMPLE);
    memcpy(&header[36], "data", 4);
    write_le32(&header[40], data_size);

    if (fseek(file, 0, SEEK_SET) != 0) {
        return ESP_FAIL;
    }
    if (fwrite(header, 1, sizeof(header), file) != sizeof(header)) {
        return ESP_FAIL;
    }

    return fflush(file) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t recover_partial_file_locked(const char *part_path, bool *recovered, bool *removed)
{
    struct stat st = {0};
    char ready_path[FILE_STATE_PATH_MAX_LEN];

    if (recovered) {
        *recovered = false;
    }
    if (removed) {
        *removed = false;
    }
    if (!part_path) {
        return ESP_ERR_INVALID_ARG;
    }
    if (stat(part_path, &st) != 0) {
        ESP_LOGW(TAG, "Failed to stat partial file %s: errno=%d", part_path, errno);
        return ESP_FAIL;
    }
    if (st.st_size <= 44) {
        if (remove(part_path) != 0) {
            ESP_LOGW(TAG, "Failed to remove tiny partial file %s: errno=%d", part_path, errno);
            return ESP_FAIL;
        }
        if (removed) {
            *removed = true;
        }
        ESP_LOGI(TAG, "Removed tiny partial file %s", part_path);
        return ESP_OK;
    }
    if (build_ready_path_from_part(part_path, ready_path, sizeof(ready_path)) != ESP_OK) {
        return ESP_FAIL;
    }
    if (path_exists_locked(ready_path)) {
        ESP_LOGW(TAG, "Cannot recover %s because %s already exists", part_path, ready_path);
        return ESP_ERR_INVALID_STATE;
    }

    FILE *file = fopen(part_path, "r+b");
    if (!file) {
        ESP_LOGW(TAG, "Failed to reopen partial file %s: errno=%d", part_path, errno);
        return ESP_FAIL;
    }

    esp_err_t err = write_wav_header_file(file, (uint64_t)st.st_size - 44U);
    fclose(file);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to repair WAV header for %s", part_path);
        return err;
    }
    if (rename(part_path, ready_path) != 0) {
        ESP_LOGW(TAG, "Failed to rename recovered file %s to %s: errno=%d",
                 part_path, ready_path, errno);
        return ESP_FAIL;
    }

    if (recovered) {
        *recovered = true;
    }
    ESP_LOGI(TAG, "Recovered partial recording %s -> %s", part_path, ready_path);
    return ESP_OK;
}

static void recover_orphan_partials_locked(char *status_msg, size_t status_msg_size)
{
    if (status_msg && status_msg_size > 0) {
        status_msg[0] = '\0';
    }

    char recording_part_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(recording_part_path, sizeof(recording_part_path), NULL, 0, NULL, 0);

    DIR *dir = opendir(SD_MOUNT_POINT);
    if (!dir) {
        if (status_msg && status_msg_size > 0) {
            strlcpy(status_msg, "partial recovery failed", status_msg_size);
        }
        return;
    }

    uint32_t recovered_count = 0;
    uint32_t removed_count = 0;
    uint32_t failed_count = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (!path_has_extension(entry->d_name, ".part")) {
            continue;
        }

        char part_path[FILE_STATE_PATH_MAX_LEN];
        if (!build_entry_path(entry->d_name, part_path, sizeof(part_path))) {
            failed_count++;
            continue;
        }
        if (paths_equal(part_path, recording_part_path)) {
            continue;
        }

        bool recovered = false;
        bool removed = false;
        if (recover_partial_file_locked(part_path, &recovered, &removed) != ESP_OK) {
            failed_count++;
            continue;
        }
        if (recovered) {
            recovered_count++;
        } else if (removed) {
            removed_count++;
        }
    }
    closedir(dir);

    if (!status_msg || status_msg_size == 0) {
        return;
    }
    if (failed_count > 0) {
        strlcpy(status_msg, "partial recovery failed", status_msg_size);
    } else if (recovered_count > 0) {
        strlcpy(status_msg, "recovered partial file", status_msg_size);
    } else if (removed_count > 0) {
        strlcpy(status_msg, "removed tiny partial", status_msg_size);
    }
}

static bool stem_is_available_locked(const char *stem)
{
    char part_path[FILE_STATE_PATH_MAX_LEN];
    char ready_path[FILE_STATE_PATH_MAX_LEN];
    char recording_part_path[FILE_STATE_PATH_MAX_LEN];
    char recording_ready_path[FILE_STATE_PATH_MAX_LEN];
    char uploading_path[FILE_STATE_PATH_MAX_LEN];

    build_path(stem, ".part", part_path, sizeof(part_path));
    build_path(stem, ".wav", ready_path, sizeof(ready_path));
    copy_state_paths(recording_part_path, sizeof(recording_part_path),
                     recording_ready_path, sizeof(recording_ready_path),
                     uploading_path, sizeof(uploading_path));

    if (path_exists_locked(part_path) || path_exists_locked(ready_path)) {
        return false;
    }
    if (paths_equal(part_path, recording_part_path) || paths_equal(ready_path, recording_ready_path) ||
        paths_equal(ready_path, uploading_path)) {
        return false;
    }

    return true;
}

static esp_err_t allocate_recording_paths_locked(char *part_path, size_t part_path_size,
                                                 char *ready_path, size_t ready_path_size)
{
    char stem[32] = {0};

    if (rtc_pcf8563_format_timestamp(stem, sizeof(stem))) {
        if (stem_is_available_locked(stem)) {
            build_path(stem, ".part", part_path, part_path_size);
            build_path(stem, ".wav", ready_path, ready_path_size);
            return ESP_OK;
        }

        for (int suffix = 1; suffix <= 99; suffix++) {
            char candidate[40] = {0};
            snprintf(candidate, sizeof(candidate), "%s_%02d", stem, suffix);
            if (stem_is_available_locked(candidate)) {
                build_path(candidate, ".part", part_path, part_path_size);
                build_path(candidate, ".wav", ready_path, ready_path_size);
                return ESP_OK;
            }
        }
    }

    for (int index = 1; index <= 9999; index++) {
        char candidate[32] = {0};
        snprintf(candidate, sizeof(candidate), "REC_FALLBACK_%04d", index);
        if (stem_is_available_locked(candidate)) {
            build_path(candidate, ".part", part_path, part_path_size);
            build_path(candidate, ".wav", ready_path, ready_path_size);
            return ESP_OK;
        }
    }

    return ESP_ERR_NOT_FOUND;
}

static esp_err_t refresh_inventory_locked(const char *last_error)
{
    DIR *dir = opendir(SD_MOUNT_POINT);
    if (!dir) {
        ESP_LOGE(TAG, "Failed to open SD root for file state scan: errno=%d", errno);
        app_state_update_file_state(0, 0, last_error ? last_error : "scan open failed");
        return ESP_FAIL;
    }

    char recording_part_path[FILE_STATE_PATH_MAX_LEN];
    char recording_ready_path[FILE_STATE_PATH_MAX_LEN];
    char uploading_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(recording_part_path, sizeof(recording_part_path),
                     recording_ready_path, sizeof(recording_ready_path),
                     uploading_path, sizeof(uploading_path));

    uint32_t ready_count = 0;
    uint32_t partial_count = 0;
    struct dirent *entry = NULL;

    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char path[FILE_STATE_PATH_MAX_LEN];
        if (!build_entry_path(entry->d_name, path, sizeof(path))) {
            ESP_LOGW(TAG, "Skipping overlong file state entry: %s", entry->d_name);
            continue;
        }

        if (path_has_extension(entry->d_name, ".wav")) {
            if (!paths_equal(path, uploading_path) &&
                !paths_equal(path, recording_ready_path)) {
                ready_count++;
            }
        } else if (path_has_extension(entry->d_name, ".part") &&
                   !paths_equal(path, recording_part_path)) {
            partial_count++;
        }
    }

    closedir(dir);
    app_state_update_file_state(ready_count, partial_count, last_error);
    return ESP_OK;
}

static void file_state_task(void *arg)
{
    (void)arg;
    bool mounted_last = false;
    bool recovery_pending = true;

    while (1) {
        bool mounted = sd_card_is_mounted();
        if (mounted) {
            if (!mounted_last) {
                recovery_pending = true;
            }
            if (sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS)) == ESP_OK) {
                char recovery_status[48] = {0};
                if (recovery_pending) {
                    recover_orphan_partials_locked(recovery_status, sizeof(recovery_status));
                    recovery_pending = false;
                }
                (void)refresh_inventory_locked(recovery_status[0] ? recovery_status : NULL);
                sd_card_unlock();
            }
        } else {
            recovery_pending = true;
            app_state_update_file_state(0, 0, NULL);
        }
        mounted_last = mounted;

        vTaskDelay(pdMS_TO_TICKS(FILE_STATE_SCAN_INTERVAL_MS));
    }
}

void file_state_start(void)
{
    if (xTaskCreate(file_state_task, "file_state", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create file_state task");
    }
}

esp_err_t file_state_begin_recording(char *part_path, size_t part_path_size,
                                     char *ready_path, size_t ready_path_size)
{
    if (!part_path || part_path_size == 0 || !ready_path || ready_path_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    err = allocate_recording_paths_locked(part_path, part_path_size, ready_path, ready_path_size);
    if (err == ESP_OK) {
        set_recording_paths(part_path, ready_path);
        (void)refresh_inventory_locked(NULL);
    }

    sd_card_unlock();
    return err;
}

esp_err_t file_state_finalize_recording(const char *part_path, const char *ready_path)
{
    if (!part_path || !ready_path) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    esp_err_t result = ESP_OK;
    if (rename(part_path, ready_path) != 0) {
        ESP_LOGE(TAG, "Failed to rename %s to %s: errno=%d", part_path, ready_path, errno);
        result = ESP_FAIL;
    }

    (void)refresh_inventory_locked(result == ESP_OK ? NULL : "rename failed");
    sd_card_unlock();
    return result;
}

esp_err_t file_state_keep_partial(const char *part_path)
{
    if (!part_path) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    if (!file_state_is_recording_path(part_path)) {
        ESP_LOGW(TAG, "Keeping partial file outside active recording claim: %s", part_path);
    }

    clear_recording_paths();
    (void)refresh_inventory_locked("partial file kept");
    sd_card_unlock();
    return ESP_OK;
}

esp_err_t file_state_abort_recording(const char *part_path)
{
    if (!part_path) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    if (path_exists_locked(part_path) && remove(part_path) != 0) {
        ESP_LOGW(TAG, "Failed to remove aborted recording %s: errno=%d", part_path, errno);
    }

    clear_recording_paths();
    (void)refresh_inventory_locked(NULL);
    sd_card_unlock();
    return ESP_OK;
}

esp_err_t file_state_claim_next_ready(char *ready_path, size_t ready_path_size)
{
    if (!ready_path || ready_path_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ready_path[0] = '\0';

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    char uploading_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(NULL, 0, NULL, 0, uploading_path, sizeof(uploading_path));
    if (uploading_path[0] != '\0') {
        sd_card_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    DIR *dir = opendir(SD_MOUNT_POINT);
    if (!dir) {
        sd_card_unlock();
        return ESP_FAIL;
    }

    struct dirent *entry = NULL;
    char recording_ready_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(NULL, 0, recording_ready_path, sizeof(recording_ready_path), NULL, 0);

    while ((entry = readdir(dir)) != NULL) {
        if (!path_has_extension(entry->d_name, ".wav")) {
            continue;
        }

        char path[FILE_STATE_PATH_MAX_LEN];
        if (!build_entry_path(entry->d_name, path, sizeof(path))) {
            ESP_LOGW(TAG, "Skipping overlong ready file entry: %s", entry->d_name);
            continue;
        }
        if (paths_equal(path, recording_ready_path)) {
            continue;
        }

        strlcpy(ready_path, path, ready_path_size);
        break;
    }

    closedir(dir);

    if (ready_path[0] == '\0') {
        sd_card_unlock();
        return ESP_ERR_NOT_FOUND;
    }

    set_uploading_path(ready_path);
    (void)refresh_inventory_locked(NULL);
    sd_card_unlock();
    return ESP_OK;
}

esp_err_t file_state_complete_upload_delete(const char *ready_path)
{
    if (!ready_path) {
        return ESP_ERR_INVALID_ARG;
    }

    char uploading_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(NULL, 0, NULL, 0, uploading_path, sizeof(uploading_path));
    if (uploading_path[0] == '\0' || !paths_equal(ready_path, uploading_path)) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    if (remove(ready_path) != 0) {
        err = ESP_FAIL;
        ESP_LOGE(TAG, "Failed to remove uploaded file %s: errno=%d", ready_path, errno);
    }

    set_uploading_path(NULL);
    (void)refresh_inventory_locked(err == ESP_OK ? "uploaded file deleted" : "delete uploaded file failed");
    sd_card_unlock();
    return err;
}

esp_err_t file_state_delete_oldest_ready(char *deleted_path, size_t deleted_path_size)
{
    if (deleted_path && deleted_path_size > 0) {
        deleted_path[0] = '\0';
    }

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    char recording_ready_path[FILE_STATE_PATH_MAX_LEN];
    char uploading_path[FILE_STATE_PATH_MAX_LEN];
    char oldest_ready_path[FILE_STATE_PATH_MAX_LEN] = {0};
    copy_state_paths(NULL, 0, recording_ready_path, sizeof(recording_ready_path),
                     uploading_path, sizeof(uploading_path));

    DIR *dir = opendir(SD_MOUNT_POINT);
    if (!dir) {
        sd_card_unlock();
        return ESP_FAIL;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (!path_has_extension(entry->d_name, ".wav")) {
            continue;
        }

        char path[FILE_STATE_PATH_MAX_LEN];
        if (!build_entry_path(entry->d_name, path, sizeof(path))) {
            ESP_LOGW(TAG, "Skipping overlong ready file entry: %s", entry->d_name);
            continue;
        }
        if (paths_equal(path, recording_ready_path) || paths_equal(path, uploading_path)) {
            continue;
        }
        if (path_is_older_than(path, oldest_ready_path)) {
            strlcpy(oldest_ready_path, path, sizeof(oldest_ready_path));
        }
    }

    closedir(dir);

    if (oldest_ready_path[0] == '\0') {
        sd_card_unlock();
        return ESP_ERR_NOT_FOUND;
    }

    if (remove(oldest_ready_path) != 0) {
        ESP_LOGE(TAG, "Failed to remove oldest ready file %s: errno=%d", oldest_ready_path, errno);
        sd_card_unlock();
        return ESP_FAIL;
    }

    if (deleted_path && deleted_path_size > 0) {
        strlcpy(deleted_path, oldest_ready_path, deleted_path_size);
    }

    ESP_LOGW(TAG, "Removed oldest ready file to recover SD space: %s", oldest_ready_path);
    (void)refresh_inventory_locked("oldest ready file deleted for SD recovery");
    sd_card_unlock();
    return ESP_OK;
}

void file_state_release_upload(const char *ready_path)
{
    char uploading_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(NULL, 0, NULL, 0, uploading_path, sizeof(uploading_path));

    if (ready_path && uploading_path[0] != '\0' && !paths_equal(ready_path, uploading_path)) {
        return;
    }

    if (sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return;
    }

    set_uploading_path(NULL);
    (void)refresh_inventory_locked(NULL);
    sd_card_unlock();
}

bool file_state_is_recording_path(const char *path)
{
    char recording_part_path[FILE_STATE_PATH_MAX_LEN];
    char recording_ready_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(recording_part_path, sizeof(recording_part_path),
                     recording_ready_path, sizeof(recording_ready_path), NULL, 0);
    return paths_equal(path, recording_part_path) || paths_equal(path, recording_ready_path);
}

bool file_state_is_uploading_path(const char *path)
{
    char uploading_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(NULL, 0, NULL, 0, uploading_path, sizeof(uploading_path));
    return paths_equal(path, uploading_path);
}

#include "file_state.h"

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app_state.h"
#include "board_config.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ogg_opus.h"
#include "rtc_pcf8563.h"
#include "sd_card.h"

static const char *TAG = "FileState";

#define FILE_STATE_SCAN_INTERVAL_MS 5000
#define FILE_STATE_SD_LOCK_TIMEOUT_MS 2000
#define FILE_STATE_PATH_MAX_LEN 64

#if !defined(CONFIG_FATFS_LFN_HEAP) && !defined(CONFIG_FATFS_LFN_STACK)
#error "EchoSync recording filenames require FatFs long filename support."
#endif

static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_recording_part_path[FILE_STATE_PATH_MAX_LEN];
static char s_recording_ready_path[FILE_STATE_PATH_MAX_LEN];
static char s_uploading_path[FILE_STATE_PATH_MAX_LEN];
static file_state_ready_callback_t s_ready_callback;

static void notify_ready_callback(void)
{
    file_state_ready_callback_t cb = NULL;

    portENTER_CRITICAL(&s_state_lock);
    cb = s_ready_callback;
    portEXIT_CRITICAL(&s_state_lock);

    if (cb) {
        cb();
    }
}

static bool path_has_extension(const char *name, const char *ext)
{
    size_t name_len = strlen(name);
    size_t ext_len = strlen(ext);

    return name_len >= ext_len && strcmp(name + name_len - ext_len, ext) == 0;
}

static bool path_is_ready_audio(const char *name)
{
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    return path_has_extension(name, ".wav") ||
           (strncmp(base, "REC_", 4) == 0 && path_has_extension(name, ".opus"));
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

// Repair only length fields. Existing recordings carry their own codec and clock.
static esp_err_t recover_partial_file_locked(const char *part_path, bool *recovered, bool *removed)
{
    struct stat st;
    char ready_path[FILE_STATE_PATH_MAX_LEN];
    if (recovered) *recovered = false;
    if (removed) *removed = false;
    if (!part_path || stat(part_path, &st) != 0 ||
        build_ready_path_from_part(part_path, ready_path, sizeof(ready_path)) != ESP_OK) {
        return ESP_FAIL;
    }
    if (st.st_size == 0) {
        if (remove(part_path) != 0) return ESP_FAIL;
        if (removed) *removed = true;
        return ESP_OK;
    }
    FILE *file = fopen(part_path, "r+b");
    if (!file) return ESP_FAIL;

    uint8_t header[60];
    size_t got = fread(header, 1, sizeof(header), file);
    if (got >= 4 && memcmp(header, "OggS", 4) == 0) {
        size_t stem_len = strlen(part_path) - strlen(".part");
        memcpy(ready_path + stem_len, ".opus", sizeof(".opus"));
        long aligned = 0;
        int result = path_exists_locked(ready_path) ? -1 : ogg_opus_recover(file, &aligned);
        if (fclose(file) != 0 || result < 0) return ESP_FAIL;
        if (result == 0) {
            if (remove(part_path) != 0) return ESP_FAIL;
            if (removed) *removed = true;
            return ESP_OK;
        }
        if ((st.st_size != aligned && truncate(part_path, aligned) != 0) || rename(part_path, ready_path) != 0)
            return ESP_FAIL;
        if (recovered) *recovered = true;
        return ESP_OK;
    }
    if (path_exists_locked(ready_path)) { fclose(file); return ESP_FAIL; }
    bool wave = got >= 44 && memcmp(header, "RIFF", 4) == 0 &&
                memcmp(header + 8, "WAVEfmt ", 8) == 0 && header[22] == 1 && header[23] == 0;
    bool ima = wave && got == 60 && header[20] == 0x11 && header[21] == 0 &&
               header[32] == 0 && header[33] == 1 && header[34] == 4 &&
               header[38] == 0xf9 && header[39] == 1 &&
               memcmp(header + 40, "fact", 4) == 0 && memcmp(header + 52, "data", 4) == 0;
    bool pcm16 = wave && header[20] == 1 && header[21] == 0 && header[32] == 2 &&
                 header[33] == 0 && header[34] == 16 && header[35] == 0 &&
                 memcmp(header + 36, "data", 4) == 0;
    bool pcm24 = wave && header[20] == 1 && header[21] == 0 && header[32] == 3 &&
                 header[33] == 0 && header[34] == 24 && header[35] == 0 &&
                 memcmp(header + 36, "data", 4) == 0;
    if (!ima && !pcm16 && !pcm24) {
        fclose(file);
        ESP_LOGW(TAG, "Unrecognized partial WAV header in %s", part_path);
        return ESP_FAIL;
    }
    const uint32_t header_size = ima ? 60 : 44;
    const uint32_t block_size = ima ? 256 : (pcm24 ? 3 : 2);
    uint64_t blocks = ((uint64_t)st.st_size - header_size) / block_size;
    if (blocks == 0) {
        fclose(file);
        if (remove(part_path) != 0) return ESP_FAIL;
        if (removed) *removed = true;
        return ESP_OK;
    }
    if (blocks > (UINT32_MAX - header_size) / block_size || (ima && blocks > UINT32_MAX / 505U)) {
        fclose(file);
        return ESP_FAIL;
    }
    uint32_t data_bytes = (uint32_t)blocks * block_size;
    write_le32(header + 4, header_size - 8 + data_bytes);
    write_le32(header + header_size - 4, data_bytes);
    if (ima) write_le32(header + 48, (uint32_t)blocks * 505U);
    bool ok = fseek(file, 0, SEEK_SET) == 0 && fwrite(header, 1, header_size, file) == header_size;
    if (fclose(file) != 0 || !ok) return ESP_FAIL;
    off_t aligned = (off_t)(header_size + data_bytes);
    if (st.st_size != aligned && truncate(part_path, aligned) != 0) return ESP_FAIL;
    if (rename(part_path, ready_path) != 0) return ESP_FAIL;
    if (recovered) *recovered = true;
    return ESP_OK;
}

static void recover_orphan_partials_locked(char *status_msg, size_t status_msg_size, bool *any_recovered)
{
    if (status_msg && status_msg_size > 0) {
        status_msg[0] = '\0';
    }
    if (any_recovered) {
        *any_recovered = false;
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

    if (any_recovered) {
        *any_recovered = recovered_count > 0;
    }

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
    if (path_exists_locked(ready_path)) return false;
    build_path(stem, ".opus", ready_path, sizeof(ready_path));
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

static esp_err_t allocate_recording_paths_locked(bool compressed, char *part_path, size_t part_path_size,
                                                 char *ready_path, size_t ready_path_size)
{
    const char *extension = compressed ? ".opus" : ".wav";
    char stem[32] = {0};

    if (rtc_pcf8563_format_timestamp(stem, sizeof(stem))) {
        if (stem_is_available_locked(stem)) {
            build_path(stem, ".part", part_path, part_path_size);
            build_path(stem, extension, ready_path, ready_path_size);
            return ESP_OK;
        }

        for (int suffix = 1; suffix <= 99; suffix++) {
            char candidate[40] = {0};
            snprintf(candidate, sizeof(candidate), "%s_%02d", stem, suffix);
            if (stem_is_available_locked(candidate)) {
                build_path(candidate, ".part", part_path, part_path_size);
                build_path(candidate, extension, ready_path, ready_path_size);
                return ESP_OK;
            }
        }
    }

    /* Do not reuse a fallback number after the previous upload deleted its SD copy. */
    for (int attempt = 0; attempt < 100; attempt++) {
        char candidate[32] = {0};
        snprintf(candidate, sizeof(candidate), "REC_FALLBACK_%08" PRIX32 "%08" PRIX32,
                 esp_random(), esp_random());
        if (stem_is_available_locked(candidate)) {
            build_path(candidate, ".part", part_path, part_path_size);
            build_path(candidate, extension, ready_path, ready_path_size);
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

        if (path_is_ready_audio(entry->d_name)) {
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
        bool any_recovered = false;
        if (mounted) {
            if (!mounted_last) {
                recovery_pending = true;
            }
            if (sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS)) == ESP_OK) {
                char recovery_status[48] = {0};
                if (recovery_pending) {
                    recover_orphan_partials_locked(recovery_status, sizeof(recovery_status), &any_recovered);
                    recovery_pending = false;
                }
                (void)refresh_inventory_locked(recovery_status[0] ? recovery_status : NULL);
                sd_card_unlock();
            }
            if (any_recovered) {
                notify_ready_callback();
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

void file_state_register_ready_callback(file_state_ready_callback_t callback)
{
    portENTER_CRITICAL(&s_state_lock);
    s_ready_callback = callback;
    portEXIT_CRITICAL(&s_state_lock);
}

esp_err_t file_state_begin_recording(bool compressed, char *part_path, size_t part_path_size,
                                     char *ready_path, size_t ready_path_size)
{
    if (!part_path || part_path_size == 0 || !ready_path || ready_path_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    err = allocate_recording_paths_locked(compressed, part_path, part_path_size, ready_path, ready_path_size);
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

    clear_recording_paths();
    (void)refresh_inventory_locked(result == ESP_OK ? NULL : "rename failed");
    sd_card_unlock();

    if (result == ESP_OK) {
        notify_ready_callback();
    }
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
    /* A full card or write interruption need not wait for a reboot to salvage
     * a compressed segment. The WAV recovery policy is unchanged. */
    bool recovered = false;
    if (part_path[0]) {
        FILE *header = fopen(part_path, "rb");
        char magic[4];
        if (header) {
            bool opus = fread(magic, 1, sizeof(magic), header) == sizeof(magic) && !memcmp(magic, "OggS", 4);
            fclose(header);
            if (opus) (void)recover_partial_file_locked(part_path, &recovered, NULL);
        }
    }
    (void)refresh_inventory_locked(recovered ? "recovered partial file" : "partial file kept");
    sd_card_unlock();
    if (recovered) notify_ready_callback();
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

esp_err_t file_state_claim_next_ready_filtered(char *ready_path, size_t ready_path_size,
                                               file_state_path_filter_t should_skip,
                                               void *ctx)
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
    char oldest_ready_path[FILE_STATE_PATH_MAX_LEN] = {0};
    copy_state_paths(NULL, 0, recording_ready_path, sizeof(recording_ready_path), NULL, 0);

    while ((entry = readdir(dir)) != NULL) {
        if (!path_is_ready_audio(entry->d_name)) {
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
        if (should_skip && should_skip(path, ctx)) {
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

    strlcpy(ready_path, oldest_ready_path, ready_path_size);
    set_uploading_path(ready_path);
    (void)refresh_inventory_locked(NULL);
    sd_card_unlock();
    return ESP_OK;
}

esp_err_t file_state_claim_next_ready(char *ready_path, size_t ready_path_size)
{
    return file_state_claim_next_ready_filtered(ready_path, ready_path_size, NULL, NULL);
}

bool file_state_has_ready_filtered(file_state_path_filter_t should_skip, void *ctx)
{
    if (sd_card_lock(pdMS_TO_TICKS(FILE_STATE_SD_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return false;
    }

    char recording_ready_path[FILE_STATE_PATH_MAX_LEN];
    char uploading_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(NULL, 0, recording_ready_path, sizeof(recording_ready_path),
                     uploading_path, sizeof(uploading_path));

    DIR *dir = opendir(SD_MOUNT_POINT);
    if (!dir) {
        sd_card_unlock();
        return false;
    }

    bool found = false;
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (!path_is_ready_audio(entry->d_name)) {
            continue;
        }

        char path[FILE_STATE_PATH_MAX_LEN];
        if (!build_entry_path(entry->d_name, path, sizeof(path))) {
            continue;
        }
        if (paths_equal(path, recording_ready_path) || paths_equal(path, uploading_path)) {
            continue;
        }
        if (should_skip && should_skip(path, ctx)) {
            continue;
        }

        found = true;
        break;
    }

    closedir(dir);
    sd_card_unlock();
    return found;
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
        if (!path_is_ready_audio(entry->d_name)) {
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

bool file_state_is_recording_active(void)
{
    char recording_part_path[FILE_STATE_PATH_MAX_LEN];
    copy_state_paths(recording_part_path, sizeof(recording_part_path), NULL, 0, NULL, 0);
    return recording_part_path[0] != '\0';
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

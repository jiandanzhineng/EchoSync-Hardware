#include "webdav_client.h"
#include "recording_day.h"
#include "wifi_manager.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "app_state.h"
#include "board_config.h"
#include "config_store.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "file_state.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_card.h"

static const char *TAG = "WebDAVClient";

#define WEBDAV_TEST_TASK_STACK_SIZE 7168
#define WEBDAV_TEST_TASK_PRIORITY 4
#define WEBDAV_TEST_FILENAME "success_connection.txt"
#define WEBDAV_TEST_LOCAL_FILE_PATH SD_MOUNT_POINT "/WEBDAV_TEST.TXT"
#define WEBDAV_TARGET_URL_MAX_LEN 512
#define WEBDAV_TEST_PAYLOAD_MAX_LEN 320
#define WEBDAV_FILE_BUFFER_SIZE 4096
#define WEBDAV_HTTP_BUFFER_SIZE 4096
#define WEBDAV_HTTP_BUFFER_SIZE_TX 8192
#define WEBDAV_HTTP_TIMEOUT_MS 15000
#define WEBDAV_SD_LOCK_TIMEOUT_MS 2000
#define WEBDAV_SLOW_WRITE_THRESHOLD_MS 250
#define WEBDAV_AUTO_IDLE_POLL_INTERVAL_MS 15000
#define WEBDAV_AUTO_BACKLOG_POLL_INTERVAL_MS 1000
#define WEBDAV_AUTO_BUSY_POLL_INTERVAL_MS 1000
#define WEBDAV_AUTO_ERROR_POLL_INTERVAL_MS 5000
#define WEBDAV_AUTO_WAIT_POLL_INTERVAL_MS 2000
#define WEBDAV_BACKOFF_MAX_ENTRIES 16

typedef struct {
    bool in_use;
    char path[64];
    uint32_t fail_count;
    TickType_t next_retry_tick;
    TickType_t last_fail_tick;
} webdav_backoff_entry_t;

static const uint32_t s_backoff_delays_ms[] = {
    30000U,
    60000U,
    180000U,
    600000U,
};

static portMUX_TYPE s_webdav_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_backoff_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_test_running;
static bool s_auto_request;
static uint32_t s_config_generation;
static TaskHandle_t s_auto_task;
static webdav_backoff_entry_t s_backoff_table[WEBDAV_BACKOFF_MAX_ENTRIES];

static void backoff_clear_all(void)
{
    portENTER_CRITICAL(&s_backoff_lock);
    memset(s_backoff_table, 0, sizeof(s_backoff_table));
    portEXIT_CRITICAL(&s_backoff_lock);
}

static void backoff_clear_path(const char *path)
{
    if (!path || path[0] == '\0') {
        return;
    }

    portENTER_CRITICAL(&s_backoff_lock);
    for (size_t i = 0; i < WEBDAV_BACKOFF_MAX_ENTRIES; i++) {
        if (s_backoff_table[i].in_use && strcmp(s_backoff_table[i].path, path) == 0) {
            memset(&s_backoff_table[i], 0, sizeof(s_backoff_table[i]));
            break;
        }
    }
    portEXIT_CRITICAL(&s_backoff_lock);
}

static void backoff_record_failure(const char *path)
{
    if (!path || path[0] == '\0') {
        return;
    }

    const TickType_t now = xTaskGetTickCount();
    const size_t num_delays = sizeof(s_backoff_delays_ms) / sizeof(s_backoff_delays_ms[0]);

    portENTER_CRITICAL(&s_backoff_lock);
    int match_idx = -1;
    int free_idx = -1;
    int evict_idx = 0;

    for (size_t i = 0; i < WEBDAV_BACKOFF_MAX_ENTRIES; i++) {
        if (!s_backoff_table[i].in_use) {
            if (free_idx < 0) {
                free_idx = (int)i;
            }
            continue;
        }
        if (strcmp(s_backoff_table[i].path, path) == 0) {
            match_idx = (int)i;
            break;
        }
        if ((int32_t)(s_backoff_table[i].last_fail_tick - s_backoff_table[evict_idx].last_fail_tick) < 0) {
            evict_idx = (int)i;
        }
    }

    int target_idx = match_idx >= 0 ? match_idx : (free_idx >= 0 ? free_idx : evict_idx);
    webdav_backoff_entry_t *entry = &s_backoff_table[target_idx];
    if (match_idx < 0) {
        memset(entry, 0, sizeof(*entry));
        entry->in_use = true;
        strlcpy(entry->path, path, sizeof(entry->path));
    }

    entry->fail_count++;
    size_t delay_idx = entry->fail_count > num_delays ? (num_delays - 1) : (size_t)(entry->fail_count - 1);
    uint32_t delay_ms = s_backoff_delays_ms[delay_idx];
    entry->last_fail_tick = now;
    entry->next_retry_tick = now + pdMS_TO_TICKS(delay_ms);
    uint32_t fail_count = entry->fail_count;
    portEXIT_CRITICAL(&s_backoff_lock);

    ESP_LOGW(TAG, "Scheduled upload backoff for %s: fail_count=%lu delay=%lu ms",
             path, (unsigned long)fail_count, (unsigned long)delay_ms);
}

static bool backoff_should_skip_cb(const char *path, void *ctx)
{
    (void)ctx;
    if (!path || path[0] == '\0') {
        return false;
    }

    const TickType_t now = xTaskGetTickCount();
    bool skip = false;

    portENTER_CRITICAL(&s_backoff_lock);
    for (size_t i = 0; i < WEBDAV_BACKOFF_MAX_ENTRIES; i++) {
        if (!s_backoff_table[i].in_use) {
            continue;
        }
        if (strcmp(s_backoff_table[i].path, path) == 0) {
            if ((int32_t)(now - s_backoff_table[i].next_retry_tick) < 0) {
                skip = true;
            }
            break;
        }
    }
    portEXIT_CRITICAL(&s_backoff_lock);

    return skip;
}

static bool backoff_has_entries(void)
{
    bool has_any = false;

    portENTER_CRITICAL(&s_backoff_lock);
    for (size_t i = 0; i < WEBDAV_BACKOFF_MAX_ENTRIES; i++) {
        if (s_backoff_table[i].in_use) {
            has_any = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_backoff_lock);

    return has_any;
}

static uint32_t backoff_next_wait_ms(uint32_t fallback_ms)
{
    const TickType_t now = xTaskGetTickCount();
    bool found_active = false;
    TickType_t min_remaining_ticks = 0;

    portENTER_CRITICAL(&s_backoff_lock);
    for (size_t i = 0; i < WEBDAV_BACKOFF_MAX_ENTRIES; i++) {
        if (!s_backoff_table[i].in_use) {
            continue;
        }
        int32_t diff = (int32_t)(s_backoff_table[i].next_retry_tick - now);
        TickType_t rem = diff > 0 ? (TickType_t)diff : 0;
        if (!found_active || rem < min_remaining_ticks) {
            found_active = true;
            min_remaining_ticks = rem;
        }
    }
    portEXIT_CRITICAL(&s_backoff_lock);

    if (!found_active) {
        return fallback_ms;
    }

    uint32_t wait_ms = (uint32_t)min_remaining_ticks * (uint32_t)portTICK_PERIOD_MS;
    if (wait_ms < 1000U) {
        wait_ms = 1000U;
    }
    if (wait_ms > fallback_ms) {
        wait_ms = fallback_ms;
    }
    return wait_ms;
}

static void wait_for_auto_upload_event(uint32_t timeout_ms)
{
    TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    if (timeout_ms > 0 && ticks == 0) {
        ticks = 1;
    }
    (void)ulTaskNotifyTake(pdTRUE, ticks);
}

static void log_webdav_memory_snapshot(const char *stage)
{
    ESP_LOGI(TAG,
             "Memory %s: internal=%lu largest_internal=%lu dma=%lu largest_dma=%lu psram=%lu",
             stage ? stage : "snapshot",
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void webdav_client_finish(bool success, int http_code, const char *target,
                                 const char *result, const char *last_error)
{
    bool auto_request = false;

    portENTER_CRITICAL(&s_webdav_lock);
    s_test_running = false;
    auto_request = s_auto_request;
    s_auto_request = false;
    portEXIT_CRITICAL(&s_webdav_lock);

    if (auto_request) {
        bool backlog_pending = success ? false : app_state_sd_mounted();
        app_state_update_webdav_auto(true, false, backlog_pending,
                                     result ? result : (success ? "auto upload ok" : "auto upload failed"),
                                     success ? NULL : last_error);
    }

    app_state_update_webdav_test(false, http_code, target, result,
                                 success ? NULL : last_error);
}

static bool webdav_client_begin_internal(bool auto_request)
{
    bool allowed = false;

    portENTER_CRITICAL(&s_webdav_lock);
    if (!s_test_running) {
        s_test_running = true;
        s_auto_request = auto_request;
        allowed = true;
    }
    portEXIT_CRITICAL(&s_webdav_lock);

    return allowed;
}

static bool webdav_client_begin(void)
{
    return webdav_client_begin_internal(false);
}

static void trim_trailing_slashes(char *text)
{
    size_t len = text ? strlen(text) : 0;
    while (len > 0 && text[len - 1] == '/') {
        text[--len] = '\0';
    }
}

static esp_err_t build_directory_url(const echo_config_t *config, char *out, size_t out_size)
{
    if (!config || !out || out_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!config_store_is_webdav_url_allowed(config->webdav_url) || config->webdav_url[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    if (!config_store_is_upload_dir_allowed(config->upload_dir)) {
        return ESP_ERR_INVALID_STATE;
    }

    char base[CONFIG_STORE_WEBDAV_URL_MAX_LEN];
    char upload_dir[CONFIG_STORE_UPLOAD_DIR_MAX_LEN];
    strlcpy(base, config->webdav_url, sizeof(base));
    strlcpy(upload_dir, config->upload_dir, sizeof(upload_dir));
    trim_trailing_slashes(base);
    if (strcmp(upload_dir, "/") != 0) {
        trim_trailing_slashes(upload_dir);
    }

    if (strcmp(upload_dir, "/") == 0) {
        int written = snprintf(out, out_size, "%s/", base);
        if (written < 0 || (size_t)written >= out_size) {
            return ESP_ERR_INVALID_SIZE;
        }
        return ESP_OK;
    }

    int written = snprintf(out, out_size, "%s%s/", base, upload_dir);
    if (written < 0 || (size_t)written >= out_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

static esp_err_t build_target_url_for_filename(const echo_config_t *config,
                                               const char *filename,
                                               const char *day,
                                               char *out,
                                               size_t out_size)
{
    if (!filename || !out || out_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char directory_url[WEBDAV_TARGET_URL_MAX_LEN] = {0};
    esp_err_t err = build_directory_url(config, directory_url, sizeof(directory_url));
    if (err != ESP_OK) {
        return err;
    }

    int written = snprintf(out, out_size, "%s%s/%s", directory_url, day, filename);
    if (written < 0 || (size_t)written >= out_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

static bool is_success_status(int http_code)
{
    return http_code == 200 || http_code == 201 || http_code == 204;
}

static void describe_http_failure(int http_code, bool target_is_root,
                                  char *result, size_t result_size,
                                  char *error, size_t error_size)
{
    if (http_code == 404) {
        strlcpy(result, "remote path not found", result_size);
        if (target_is_root) {
            strlcpy(error, "http 404 (root path rejected, try /EchoSync)", error_size);
        } else {
            strlcpy(error, "http 404 (directory missing or path invalid)", error_size);
        }
        return;
    }

    if (http_code == 401) {
        strlcpy(result, "authentication failed", result_size);
        strlcpy(error, "http 401 (check account and app password)", error_size);
        return;
    }

    if (http_code == 403) {
        strlcpy(result, "access denied", result_size);
        strlcpy(error, "http 403 (server refused this WebDAV path)", error_size);
        return;
    }

    snprintf(result, result_size, "test upload failed");
    snprintf(error, error_size, "http %d", http_code);
}

static bool webdav_upload_prerequisites_ready(bool require_usb, char *reason, size_t reason_size)
{
    if (!app_state_sd_mounted()) {
        if (reason && reason_size > 0) {
            strlcpy(reason, "sd not mounted", reason_size);
        }
        return false;
    }
    if (!app_state_wifi_sta_connected()) {
        if (reason && reason_size > 0) {
            strlcpy(reason, "wifi not connected", reason_size);
        }
        return false;
    }
    if (require_usb && !app_state_usb_present()) {
        if (reason && reason_size > 0) {
            strlcpy(reason, "usb not present", reason_size);
        }
        return false;
    }

    if (reason && reason_size > 0) {
        reason[0] = '\0';
    }
    return true;
}

static esp_http_client_handle_t init_webdav_client(const echo_config_t *config,
                                                   const char *url,
                                                   esp_http_client_method_t method)
{
    esp_http_client_config_t http_cfg = {
        .url = url,
        .method = method,
        .timeout_ms = WEBDAV_HTTP_TIMEOUT_MS,
        .buffer_size = WEBDAV_HTTP_BUFFER_SIZE,
        .buffer_size_tx = WEBDAV_HTTP_BUFFER_SIZE_TX,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    if (config->webdav_username[0] != '\0' || config->webdav_password[0] != '\0') {
        http_cfg.username = config->webdav_username;
        http_cfg.password = config->webdav_password;
        http_cfg.auth_type = HTTP_AUTH_TYPE_BASIC;
    }

    return esp_http_client_init(&http_cfg);
}

static esp_err_t perform_webdav_request(const echo_config_t *config,
                                        esp_http_client_method_t method,
                                        const char *url,
                                        const char *content_type,
                                        const char *body,
                                        size_t body_len,
                                        const char *extra_header_key,
                                        const char *extra_header_value,
                                        int *http_code_out,
                                        char *error,
                                        size_t error_size)
{
    esp_http_client_handle_t client = init_webdav_client(config, url, method);
    if (!client) {
        if (error && error_size > 0) {
            strlcpy(error, "http client init failed", error_size);
        }
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "User-Agent", "EchoSync/1.0");
    if (content_type) {
        esp_http_client_set_header(client, "Content-Type", content_type);
    }
    if (extra_header_key && extra_header_value) {
        esp_http_client_set_header(client, extra_header_key, extra_header_value);
    }

    esp_err_t err = esp_http_client_open(client, body ? body_len : 0);
    if (err == ESP_OK && body && body_len > 0) {
        int written = esp_http_client_write(client, body, body_len);
        if (written < 0 || written != (int)body_len) {
            err = ESP_FAIL;
            if (error && error_size > 0) {
                strlcpy(error, "payload write failed", error_size);
            }
        }
    }

    if (err == ESP_OK) {
        int64_t header_len = esp_http_client_fetch_headers(client);
        if (header_len < 0) {
            err = ESP_FAIL;
            if (error && error_size > 0) {
                strlcpy(error, "response read failed", error_size);
            }
        }
    }

    if (http_code_out) {
        *http_code_out = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
    }

    if (err != ESP_OK && error && error_size > 0 && error[0] == '\0') {
        strlcpy(error, esp_err_to_name(err), error_size);
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

static esp_err_t write_test_file_to_sd(const char *local_path,
                                       const char *payload,
                                       char *error,
                                       size_t error_size)
{
    if (!local_path || !payload || !error || error_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    error[0] = '\0';

    if (!sd_card_is_mounted()) {
        strlcpy(error, "sd not mounted", error_size);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = sd_card_begin_session(pdMS_TO_TICKS(WEBDAV_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        strlcpy(error, "sd session unavailable", error_size);
        return err;
    }

    err = sd_card_lock(pdMS_TO_TICKS(WEBDAV_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        strlcpy(error, "sd lock failed", error_size);
        sd_card_end_session();
        return err;
    }

    FILE *file = fopen(local_path, "wb");
    if (!file) {
        snprintf(error, error_size, "open %s failed: errno=%d", local_path, errno);
        sd_card_unlock();
        sd_card_end_session();
        return ESP_FAIL;
    }

    size_t payload_len = strlen(payload);
    bool write_ok = fwrite(payload, 1, payload_len, file) == payload_len;
    bool flush_ok = fflush(file) == 0;
    bool close_ok = fclose(file) == 0;

    sd_card_unlock();
    sd_card_end_session();

    if (!write_ok || !flush_ok || !close_ok) {
        strlcpy(error, "write local test file failed", error_size);
        return ESP_FAIL;
    }

    return ESP_OK;
}

static void remove_local_test_file(const char *local_path)
{
    if (!local_path || !sd_card_is_mounted()) {
        return;
    }

    if (sd_card_begin_session(pdMS_TO_TICKS(WEBDAV_SD_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return;
    }

    if (sd_card_lock(pdMS_TO_TICKS(WEBDAV_SD_LOCK_TIMEOUT_MS)) == ESP_OK) {
        if (remove(local_path) != 0 && errno != ENOENT) {
            ESP_LOGW(TAG, "Failed to remove local test file %s: errno=%d", local_path, errno);
        }
        sd_card_unlock();
    }

    sd_card_end_session();
}

static esp_err_t lock_sd_with_timing(uint32_t timeout_ms, uint64_t *wait_us)
{
    int64_t start_us = esp_timer_get_time();
    esp_err_t err = sd_card_lock(pdMS_TO_TICKS(timeout_ms));

    if (wait_us) {
        int64_t elapsed_us = esp_timer_get_time() - start_us;
        if (elapsed_us > 0) {
            *wait_us += (uint64_t)elapsed_us;
        }
    }

    return err;
}

static char *allocate_upload_buffer(void)
{
    char *buffer = heap_caps_malloc(WEBDAV_FILE_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) {
        buffer = heap_caps_malloc(WEBDAV_FILE_BUFFER_SIZE, MALLOC_CAP_8BIT);
    }
    return buffer;
}

static esp_err_t perform_webdav_file_put(const echo_config_t *config,
                                         const char *url,
                                         const char *local_path,
                                         const char *content_type,
                                         bool require_usb,
                                         int *http_code_out,
                                         char *error,
                                         size_t error_size)
{
    int64_t upload_start_us = esp_timer_get_time();
    uint64_t sd_lock_wait_us = 0;
    uint64_t bytes_sent = 0;
    uint64_t connect_time_us = 0;
    uint64_t send_time_us = 0;
    uint64_t response_time_us = 0;
    uint64_t max_write_time_us = 0;
    uint32_t write_calls = 0;
    uint32_t slow_writes = 0;
    char prereq_error[64] = {0};
    char *buffer = NULL;

    if (!config || !url || !local_path || !error || error_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    error[0] = '\0';

    if (!webdav_upload_prerequisites_ready(require_usb, error, error_size)) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = sd_card_begin_session(pdMS_TO_TICKS(WEBDAV_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        strlcpy(error, "sd session unavailable", error_size);
        return err;
    }

    err = lock_sd_with_timing(WEBDAV_SD_LOCK_TIMEOUT_MS, &sd_lock_wait_us);
    if (err != ESP_OK) {
        strlcpy(error, "sd lock failed", error_size);
        sd_card_end_session();
        return err;
    }

    FILE *file = fopen(local_path, "rb");
    if (!file) {
        snprintf(error, error_size, "open %s failed: errno=%d", local_path, errno);
        sd_card_unlock();
        sd_card_end_session();
        return ESP_FAIL;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        strlcpy(error, "seek end failed", error_size);
        fclose(file);
        sd_card_unlock();
        sd_card_end_session();
        return ESP_FAIL;
    }

    long file_size = ftell(file);
    if (file_size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        strlcpy(error, "seek start failed", error_size);
        fclose(file);
        sd_card_unlock();
        sd_card_end_session();
        return ESP_FAIL;
    }

    sd_card_unlock();

    esp_http_client_handle_t client = init_webdav_client(config, url, HTTP_METHOD_PUT);
    if (!client) {
        strlcpy(error, "http client init failed", error_size);
        if (lock_sd_with_timing(WEBDAV_SD_LOCK_TIMEOUT_MS, &sd_lock_wait_us) == ESP_OK) {
            fclose(file);
            sd_card_unlock();
        } else {
            fclose(file);
        }
        sd_card_end_session();
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "User-Agent", "EchoSync/1.0");
    esp_http_client_set_header(client, "Content-Type", content_type ? content_type : "application/octet-stream");
    /* The test marker may be overwritten. A recording may not. */
    if (require_usb && esp_http_client_set_header(client, "If-None-Match", "*") != ESP_OK) {
        fclose(file);
        sd_card_end_session();
        esp_http_client_cleanup(client);
        strlcpy(error, "failed to set upload precondition", error_size);
        return ESP_FAIL;
    }

    buffer = allocate_upload_buffer();
    if (!buffer) {
        strlcpy(error, "upload buffer alloc failed", error_size);
        if (lock_sd_with_timing(WEBDAV_SD_LOCK_TIMEOUT_MS, &sd_lock_wait_us) == ESP_OK) {
            fclose(file);
            sd_card_unlock();
        } else {
            fclose(file);
        }
        sd_card_end_session();
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }

    int64_t connect_start_us = esp_timer_get_time();
    err = esp_http_client_open(client, file_size);
    connect_time_us = (uint64_t)(esp_timer_get_time() - connect_start_us);
    if (err == ESP_OK) {
        while (!feof(file)) {
            err = lock_sd_with_timing(WEBDAV_SD_LOCK_TIMEOUT_MS, &sd_lock_wait_us);
            if (err != ESP_OK) {
                strlcpy(error, "sd lock failed", error_size);
                break;
            }

            size_t bytes_read = fread(buffer, 1, WEBDAV_FILE_BUFFER_SIZE, file);
            bool read_error = ferror(file);
            sd_card_unlock();

            if (bytes_read == 0) {
                if (read_error) {
                    err = ESP_FAIL;
                    strlcpy(error, "file read failed", error_size);
                }
                break;
            }

            int64_t send_start_us = esp_timer_get_time();
            int written = esp_http_client_write(client, buffer, (int)bytes_read);
            int64_t send_elapsed_us = esp_timer_get_time() - send_start_us;
            if (send_elapsed_us > 0) {
                send_time_us += (uint64_t)send_elapsed_us;
                write_calls++;
                if ((uint64_t)send_elapsed_us > max_write_time_us) {
                    max_write_time_us = (uint64_t)send_elapsed_us;
                }
                if (send_elapsed_us >= (int64_t)WEBDAV_SLOW_WRITE_THRESHOLD_MS * 1000LL) {
                    slow_writes++;
                }
            }
            if (written < 0 || written != (int)bytes_read) {
                err = ESP_FAIL;
                strlcpy(error, "file upload write failed", error_size);
                break;
            }
            if (!webdav_upload_prerequisites_ready(require_usb, prereq_error, sizeof(prereq_error))) {
                err = ESP_ERR_INVALID_STATE;
                strlcpy(error, prereq_error, error_size);
                break;
            }

            bytes_sent += bytes_read;
            wifi_manager_note_transfer_progress();
            if (file_state_is_recording_active()) {
                vTaskDelay(1);
            }
        }
    }

    if (err == ESP_OK) {
        int64_t response_start_us = esp_timer_get_time();
        int64_t header_len = esp_http_client_fetch_headers(client);
        int64_t response_elapsed_us = esp_timer_get_time() - response_start_us;
        if (response_elapsed_us > 0) {
            response_time_us += (uint64_t)response_elapsed_us;
        }
        if (header_len < 0) {
            err = ESP_FAIL;
            strlcpy(error, "response read failed", error_size);
        }
    }

    if (http_code_out) {
        *http_code_out = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
    }

    if (lock_sd_with_timing(WEBDAV_SD_LOCK_TIMEOUT_MS, &sd_lock_wait_us) == ESP_OK) {
        fclose(file);
        sd_card_unlock();
    } else {
        fclose(file);
    }
    sd_card_end_session();

    app_state_update_webdav_transfer(bytes_sent,
                                     (uint64_t)((esp_timer_get_time() - upload_start_us) / 1000),
                                     sd_lock_wait_us / 1000,
                                     connect_time_us / 1000,
                                     send_time_us / 1000,
                                                 response_time_us / 1000,
                                                 write_calls,
                                                 slow_writes,
                                                 max_write_time_us / 1000);

    ESP_LOGI(TAG,
             "Upload stats: size=%" PRIu64 " bytes total=%" PRIu64 " ms connect=%" PRIu64
                 " ms send=%" PRIu64 " ms response=%" PRIu64 " ms sd_wait=%" PRIu64
                 " ms writes=%" PRIu32 " avg_write=%" PRIu64 " ms max_write=%" PRIu64
                 " ms slow_writes=%" PRIu32 " rate=%" PRIu32 " B/s",
             bytes_sent,
             (uint64_t)((esp_timer_get_time() - upload_start_us) / 1000),
             connect_time_us / 1000,
             send_time_us / 1000,
             response_time_us / 1000,
             sd_lock_wait_us / 1000,
                 write_calls,
                 write_calls > 0 ? ((send_time_us / 1000) / write_calls) : 0,
                 max_write_time_us / 1000,
                 slow_writes,
             (uint32_t)(((esp_timer_get_time() - upload_start_us) > 0 && bytes_sent > 0)
                            ? ((bytes_sent * 1000000ULL) /
                               (uint64_t)(esp_timer_get_time() - upload_start_us))
                            : 0));

    if (err != ESP_OK && error[0] == '\0') {
        strlcpy(error, esp_err_to_name(err), error_size);
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    heap_caps_free(buffer);
    return err;
}

static const char *path_basename_ptr(const char *path)
{
    if (!path) {
        return NULL;
    }

    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static esp_err_t ensure_remote_directory_exists(const echo_config_t *config,
                                                const char *day,
                                                char *error,
                                                size_t error_size)
{
    if (!config || !day || !error || error_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char base[CONFIG_STORE_WEBDAV_URL_MAX_LEN];
    char path_copy[CONFIG_STORE_UPLOAD_DIR_MAX_LEN + 11];
    char current_url[WEBDAV_TARGET_URL_MAX_LEN];

    strlcpy(base, config->webdav_url, sizeof(base));
    trim_trailing_slashes(base);
    strlcpy(path_copy, config->upload_dir, sizeof(path_copy));
    trim_trailing_slashes(path_copy);
    strlcat(path_copy, "/", sizeof(path_copy));
    strlcat(path_copy, day, sizeof(path_copy));
    current_url[0] = '\0';

    int base_written = snprintf(current_url, sizeof(current_url), "%s", base);
    if (base_written < 0 || (size_t)base_written >= sizeof(current_url)) {
        strlcpy(error, "base WebDAV URL too long", error_size);
        return ESP_ERR_INVALID_SIZE;
    }

    char *saveptr = NULL;
    char *segment = strtok_r(path_copy + 1, "/", &saveptr);
    while (segment) {
        int written = snprintf(current_url + strlen(current_url),
                               sizeof(current_url) - strlen(current_url),
                               "/%s", segment);
        if (written < 0 || (size_t)written >= sizeof(current_url) - strlen(current_url)) {
            strlcpy(error, "upload directory path too long", error_size);
            return ESP_ERR_INVALID_SIZE;
        }

        int http_code = 0;
        error[0] = '\0';
        esp_err_t err = perform_webdav_request(config, HTTP_METHOD_MKCOL, current_url,
                                               NULL, NULL, 0, NULL, NULL,
                                               &http_code, error, error_size);
        if (err != ESP_OK) {
            return err;
        }

        if (!(http_code == 201 || http_code == 200 || http_code == 204 || http_code == 405)) {
            if (http_code == 409) {
                snprintf(error, error_size,
                         "http 409 (parent directory rejected for %s)", current_url);
            } else if (http_code == 404) {
                snprintf(error, error_size,
                         "http 404 (server rejected directory %s)", current_url);
            } else {
                snprintf(error, error_size, "http %d while creating %s", http_code, current_url);
            }
            return ESP_FAIL;
        }

        segment = strtok_r(NULL, "/", &saveptr);
    }

    return ESP_OK;
}

static void build_test_payload(const echo_config_t *config, const char *wifi_ssid,
                               bool rtc_ready, bool rtc_valid, const struct tm *rtc_time,
                               echo_time_source_t rtc_source,
                               char *out, size_t out_size)
{
    const uint64_t uptime_ms = (uint64_t)(esp_timer_get_time() / 1000ULL);
    char rtc_text[48] = "unavailable";

    if (rtc_ready && rtc_valid && rtc_time) {
        snprintf(rtc_text, sizeof(rtc_text), "%04d-%02d-%02d %02d:%02d:%02d (%s)",
                 rtc_time->tm_year + 1900,
                 rtc_time->tm_mon + 1,
                 rtc_time->tm_mday,
                 rtc_time->tm_hour,
                 rtc_time->tm_min,
                 rtc_time->tm_sec,
                 app_state_time_source_name(rtc_source));
    }

    snprintf(out, out_size,
             "EchoSync WebDAV connectivity test\r\n"
             "Device: %s\r\n"
             "SSID: %s\r\n"
              "RTC: %s\r\n"
              "Uptime ms: %" PRIu64 "\r\n",
              config ? config->device_name : "EchoSync",
              wifi_ssid ? wifi_ssid : "",
              rtc_text,
              uptime_ms);
}

static void webdav_test_task(void *arg)
{
    (void)arg;

    echo_config_t config;
    char target_url[WEBDAV_TARGET_URL_MAX_LEN] = {0};
    const char *local_test_path = WEBDAV_TEST_LOCAL_FILE_PATH;
    char payload[WEBDAV_TEST_PAYLOAD_MAX_LEN] = {0};
    char result[64] = {0};
    char error[64] = {0};
    char wifi_ssid[33] = {0};
    int http_code = 0;
    esp_err_t err = ESP_OK;
    bool success = false;
    bool rtc_ready = false;
    bool rtc_valid = false;
    bool wifi_connected = false;
    struct tm rtc_time = {0};
    echo_time_source_t rtc_source = ECHO_TIME_SOURCE_INVALID;

    config_store_get_defaults(&config);
    err = config_store_load(&config);
    if (err != ESP_OK) {
        snprintf(error, sizeof(error), "config load failed: %s", esp_err_to_name(err));
        webdav_client_finish(false, 0, "", "test upload failed", error);
        vTaskDelete(NULL);
        return;
    }

    app_state_get_rtc_snapshot(&rtc_ready, &rtc_valid, &rtc_time, &rtc_source);
    char day[11] = "undated";
    if (rtc_valid && strftime(day, sizeof(day), "%Y-%m-%d", &rtc_time) == 0)
        strlcpy(day, "undated", sizeof(day));
    err = build_target_url_for_filename(&config, WEBDAV_TEST_FILENAME, day, target_url, sizeof(target_url));
    if (err != ESP_OK) {
        snprintf(error, sizeof(error), "invalid WebDAV config");
        webdav_client_finish(false, 0, "", "test upload failed", error);
        vTaskDelete(NULL);
        return;
    }

    wifi_connected = app_state_wifi_sta_connected();
    if (!wifi_connected) {
        webdav_client_finish(false, 0, target_url, "test upload failed", "wifi not connected");
        vTaskDelete(NULL);
        return;
    }

    app_state_get_wifi_sta_ssid(wifi_ssid, sizeof(wifi_ssid));
    build_test_payload(&config, wifi_ssid, rtc_ready, rtc_valid, &rtc_time, rtc_source,
                       payload, sizeof(payload));
    app_state_update_webdav_test(true, 0, target_url, "running test upload", NULL);
    log_webdav_memory_snapshot("before http client");

    err = ensure_remote_directory_exists(&config, day, error, sizeof(error));
    if (err != ESP_OK) {
        webdav_client_finish(false, 0, target_url, "test upload failed", error);
        vTaskDelete(NULL);
        return;
    }

    err = write_test_file_to_sd(local_test_path, payload, error, sizeof(error));
    if (err != ESP_OK) {
        webdav_client_finish(false, 0, local_test_path, "test upload failed", error);
        vTaskDelete(NULL);
        return;
    }

    error[0] = '\0';
    err = perform_webdav_file_put(&config, target_url, local_test_path,
                                  "text/plain; charset=utf-8",
                                  false,
                                  &http_code, error, sizeof(error));
    remove_local_test_file(local_test_path);
    if (err == ESP_OK) {
        if (is_success_status(http_code)) {
            success = true;
            strlcpy(result, "test file upload ok", sizeof(result));
            error[0] = '\0';
        } else {
            describe_http_failure(http_code, strcmp(config.upload_dir, "/") == 0,
                                  result, sizeof(result), error, sizeof(error));
        }
    } else if (error[0] == '\0') {
        snprintf(error, sizeof(error), "%s", esp_err_to_name(err));
    }

    if (success) {
        ESP_LOGI(TAG, "WebDAV test upload succeeded: %s (%d)", target_url, http_code);
        webdav_client_finish(true, http_code, target_url, result, NULL);
    } else {
        log_webdav_memory_snapshot("after http failure");
        ESP_LOGW(TAG, "WebDAV test upload failed: %s (%s)", target_url, error);
        webdav_client_finish(false, http_code, target_url,
                             result[0] != '\0' ? result : "test upload failed", error);
    }

    vTaskDelete(NULL);
}

static void webdav_ready_upload_task(void *arg)
{
    (void)arg;

    echo_config_t config;
    char ready_path[64] = {0};
    char target_url[WEBDAV_TARGET_URL_MAX_LEN] = {0};
    char result[64] = {0};
    char error[64] = {0};
    char delete_error[64] = {0};
    int http_code = 0;
    bool success = false;
    esp_err_t err = ESP_OK;

    bool is_auto_request = false;
    portENTER_CRITICAL(&s_webdav_lock);
    is_auto_request = s_auto_request;
    portEXIT_CRITICAL(&s_webdav_lock);

    config_store_get_defaults(&config);
    err = config_store_load(&config);
    if (err != ESP_OK) {
        snprintf(error, sizeof(error), "config load failed: %s", esp_err_to_name(err));
        webdav_client_finish(false, 0, "", "ready upload failed", error);
        vTaskDelete(NULL);
        return;
    }

    if (!app_state_wifi_sta_connected()) {
        webdav_client_finish(false, 0, "", "ready upload failed", "wifi not connected");
        vTaskDelete(NULL);
        return;
    }
    if (!app_state_sd_mounted()) {
        webdav_client_finish(false, 0, "", "ready upload failed", "sd not mounted");
        vTaskDelete(NULL);
        return;
    }
    if (!app_state_usb_present()) {
        webdav_client_finish(false, 0, "", "ready upload failed", "usb not present");
        vTaskDelete(NULL);
        return;
    }

    err = is_auto_request
        ? file_state_claim_next_ready_filtered(ready_path, sizeof(ready_path),
                                               backoff_should_skip_cb, NULL)
        : file_state_claim_next_ready(ready_path, sizeof(ready_path));
    if (err == ESP_ERR_NOT_FOUND) {
        webdav_client_finish(false, 0, "", "no ready file", "no finalized recording available");
        vTaskDelete(NULL);
        return;
    }
    if (err != ESP_OK) {
        snprintf(error, sizeof(error), "claim ready failed: %s", esp_err_to_name(err));
        webdav_client_finish(false, 0, "", "ready upload failed", error);
        vTaskDelete(NULL);
        return;
    }

    const char *filename = path_basename_ptr(ready_path);
    char day[11];
    recording_day(filename, day);
    err = build_target_url_for_filename(&config, filename, day, target_url, sizeof(target_url));
    if (err != ESP_OK) {
        snprintf(error, sizeof(error), "invalid WebDAV config");
        file_state_release_upload(ready_path);
        backoff_record_failure(ready_path);
        webdav_client_finish(false, 0, ready_path, "ready upload failed", error);
        webdav_client_notify_ready_file();
        vTaskDelete(NULL);
        return;
    }

    app_state_update_webdav_test(true, 0, target_url, "running ready upload", NULL);
    app_state_update_webdav_auto(true, true, true, "running ready upload", NULL);
    app_state_update_webdav_delete("", "pending", NULL);
    log_webdav_memory_snapshot("before ready upload");

    err = ensure_remote_directory_exists(&config, day, error, sizeof(error));
    if (err != ESP_OK) {
        file_state_release_upload(ready_path);
        if (webdav_upload_prerequisites_ready(true, NULL, 0)) {
            backoff_record_failure(ready_path);
        }
        webdav_client_finish(false, 0, target_url, "ready upload failed", error);
        webdav_client_notify_ready_file();
        vTaskDelete(NULL);
        return;
    }

    error[0] = '\0';
    const char *extension = strrchr(filename, '.');
    err = perform_webdav_file_put(&config, target_url, ready_path,
                                  extension && strcmp(extension, ".opus") == 0 ? "audio/ogg" : "audio/wav",
                                  true,
                                  &http_code, error, sizeof(error));
    if (err == ESP_OK) {
        if (is_success_status(http_code)) {
            success = true;
            strlcpy(result, "recording uploaded", sizeof(result));
        } else if (http_code == 412) {
            strlcpy(error, "remote recording already exists; local copy kept", sizeof(error));
        } else {
            describe_http_failure(http_code, strcmp(config.upload_dir, "/") == 0,
                                  result, sizeof(result), error, sizeof(error));
        }
    } else if (error[0] == '\0') {
        strlcpy(error, esp_err_to_name(err), sizeof(error));
    }

    if (success) {
        backoff_clear_path(ready_path);
        if (file_state_complete_upload_delete(ready_path) == ESP_OK) {
            app_state_update_webdav_delete(ready_path, "deleted local file", NULL);
        } else {
            strlcpy(delete_error, "delete local file failed", sizeof(delete_error));
            app_state_update_webdav_delete(ready_path, "delete failed", delete_error);
            file_state_release_upload(ready_path);
            strlcpy(result, "recording uploaded, delete failed", sizeof(result));
        }
        ESP_LOGI(TAG, "WebDAV ready upload succeeded: %s -> %s (%d)", ready_path, target_url, http_code);
        webdav_client_finish(true, http_code, target_url, result, NULL);
    } else {
        file_state_release_upload(ready_path);
        bool interrupted = (strcmp(error, "wifi not connected") == 0 ||
                            strcmp(error, "sd not mounted") == 0 ||
                            strcmp(error, "usb not present") == 0);
        if (interrupted) {
            app_state_update_webdav_delete(ready_path, "not deleted", "upload interrupted");
            app_state_update_webdav_auto(true, false, true, "upload interrupted", error);
        } else {
            backoff_record_failure(ready_path);
            app_state_update_webdav_delete(ready_path, "not deleted", "upload failed");
        }
        log_webdav_memory_snapshot("after ready upload failure");
        ESP_LOGW(TAG, "WebDAV ready upload failed: %s -> %s (%s)", ready_path, target_url, error);
        webdav_client_finish(false, http_code, target_url,
                             result[0] != '\0' ? result : "ready upload failed", error);
    }

    webdav_client_notify_ready_file();
    vTaskDelete(NULL);
}

static esp_err_t webdav_client_request_ready_upload_internal(bool auto_request,
                                                             const char *queued_result)
{
    if (!webdav_client_begin_internal(auto_request)) {
        return ESP_ERR_INVALID_STATE;
    }

    app_state_update_webdav_test(true, 0, "", queued_result, NULL);
    if (auto_request) {
        app_state_update_webdav_auto(true, true, true, queued_result, NULL);
    }

    if (xTaskCreate(webdav_ready_upload_task, "webdav_ready", WEBDAV_TEST_TASK_STACK_SIZE,
                    NULL, WEBDAV_TEST_TASK_PRIORITY, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_webdav_lock);
        s_test_running = false;
        s_auto_request = false;
        portEXIT_CRITICAL(&s_webdav_lock);
        app_state_update_webdav_test(false, 0, "", "ready upload failed",
                                     "task create failed");
        if (auto_request) {
            app_state_update_webdav_auto(true, false, true, "auto upload failed",
                                         "task create failed");
        }
        return ESP_FAIL;
    }

    return ESP_OK;
}

static void webdav_auto_upload_task(void *arg)
{
    (void)arg;

    echo_app_status_t status;
    echo_config_t config;
    char directory_url[WEBDAV_TARGET_URL_MAX_LEN] = {0};
    bool auto_test_pending = false;
    bool prev_wifi_connected = false;
    bool prev_usb_present = false;
    uint32_t last_config_generation = 0;

    portENTER_CRITICAL(&s_webdav_lock);
    last_config_generation = s_config_generation;
    portEXIT_CRITICAL(&s_webdav_lock);

    for (;;) {
        uint32_t next_delay_ms = WEBDAV_AUTO_IDLE_POLL_INTERVAL_MS;
        uint32_t config_generation = 0;

        portENTER_CRITICAL(&s_webdav_lock);
        config_generation = s_config_generation;
        portEXIT_CRITICAL(&s_webdav_lock);
        if (config_generation != last_config_generation) {
            auto_test_pending = true;
            last_config_generation = config_generation;
            backoff_clear_all();
        }

        app_state_get(&status);
        if ((!prev_wifi_connected && status.wifi_sta_connected) ||
            (!prev_usb_present && status.usb_present)) {
            backoff_clear_all();
        }
        prev_wifi_connected = status.wifi_sta_connected;
        prev_usb_present = status.usb_present;

        config_store_get_defaults(&config);
        bool config_valid = config_store_load(&config) == ESP_OK &&
                            build_directory_url(&config, directory_url, sizeof(directory_url)) == ESP_OK;

        if (!config_valid) {
            app_state_update_webdav_auto(true, false, false, "waiting for WebDAV config",
                                         "invalid WebDAV config");
            wait_for_auto_upload_event(WEBDAV_AUTO_ERROR_POLL_INTERVAL_MS);
            continue;
        }

        if (auto_test_pending && status.wifi_sta_connected && status.sd_mounted && status.usb_present) {
            esp_err_t test_err = webdav_client_request_auto_test_upload();
            if (test_err == ESP_OK) {
                auto_test_pending = false;
                wait_for_auto_upload_event(WEBDAV_AUTO_BUSY_POLL_INTERVAL_MS);
                continue;
            }
            if (test_err == ESP_ERR_INVALID_STATE) {
                wait_for_auto_upload_event(WEBDAV_AUTO_BUSY_POLL_INTERVAL_MS);
                continue;
            }
            auto_test_pending = false;
            app_state_update_webdav_auto(true, false, false, "auto test upload failed",
                                         "failed to start test upload");
        }

        if (!status.wifi_sta_connected || !status.sd_mounted || !status.usb_present ||
            status.file_ready_count == 0) {
            if (!status.wifi_sta_connected || !status.sd_mounted || !status.usb_present) {
                const char *reason = !status.usb_present ? "waiting for USB" :
                                     (!status.wifi_sta_connected ? "waiting for WiFi" :
                                      "waiting for SD");
                app_state_update_webdav_auto(true, false, status.file_ready_count > 0,
                                             reason, NULL);
                wait_for_auto_upload_event(WEBDAV_AUTO_WAIT_POLL_INTERVAL_MS);
            } else {
                app_state_update_webdav_auto(true, false, false, "idle", NULL);
                wait_for_auto_upload_event(next_delay_ms);
            }
            continue;
        }

        if (backoff_has_entries() && !file_state_has_ready_filtered(backoff_should_skip_cb, NULL)) {
            uint32_t wait_ms = backoff_next_wait_ms(WEBDAV_AUTO_IDLE_POLL_INTERVAL_MS);
            app_state_update_webdav_auto(true, false, true, "waiting retry backoff", NULL);
            wait_for_auto_upload_event(wait_ms);
            continue;
        }

        esp_err_t err = webdav_client_request_ready_upload_internal(true, "queued auto upload");
        if (err == ESP_ERR_INVALID_STATE) {
            app_state_update_webdav_auto(true, true, status.file_ready_count > 0,
                                         "upload busy", NULL);
            wait_for_auto_upload_event(WEBDAV_AUTO_BUSY_POLL_INTERVAL_MS);
            continue;
        }
        if (err != ESP_OK) {
            app_state_update_webdav_auto(true, false, status.file_ready_count > 0,
                                         "auto upload failed",
                                         "failed to start upload task");
            wait_for_auto_upload_event(WEBDAV_AUTO_ERROR_POLL_INTERVAL_MS);
            continue;
        }

        next_delay_ms = status.file_ready_count > 1 ?
            WEBDAV_AUTO_BACKLOG_POLL_INTERVAL_MS : WEBDAV_AUTO_IDLE_POLL_INTERVAL_MS;
        wait_for_auto_upload_event(next_delay_ms);
    }
}

void webdav_client_start(void)
{
    portENTER_CRITICAL(&s_webdav_lock);
    s_test_running = false;
    s_auto_request = false;
    portEXIT_CRITICAL(&s_webdav_lock);
    backoff_clear_all();

    app_state_update_webdav_test(false, 0, "", "idle", NULL);
    app_state_update_webdav_delete("", "idle", NULL);
    app_state_update_webdav_auto(false, false, false, "disabled", NULL);

    if (!s_auto_task) {
        if (xTaskCreate(webdav_auto_upload_task, "webdav_auto", WEBDAV_TEST_TASK_STACK_SIZE,
                        NULL, WEBDAV_TEST_TASK_PRIORITY, &s_auto_task) == pdPASS) {
            app_state_update_webdav_auto(true, false, false, "idle", NULL);
        } else {
            app_state_update_webdav_auto(false, false, false, "auto upload failed",
                                         "task create failed");
        }
    }

    file_state_register_ready_callback(webdav_client_notify_ready_file);
    ESP_LOGI(TAG, "WebDAV client ready");
}

esp_err_t webdav_client_request_test_upload(void)
{
    if (!webdav_client_begin()) {
        return ESP_ERR_INVALID_STATE;
    }

    app_state_update_webdav_test(true, 0, "", "queued test upload", NULL);

    if (xTaskCreate(webdav_test_task, "webdav_test", WEBDAV_TEST_TASK_STACK_SIZE,
                    NULL, WEBDAV_TEST_TASK_PRIORITY, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_webdav_lock);
        s_test_running = false;
        portEXIT_CRITICAL(&s_webdav_lock);
        app_state_update_webdav_test(false, 0, "", "test upload failed",
                                     "task create failed");
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t webdav_client_request_auto_test_upload(void)
{
    if (!webdav_client_begin_internal(true)) {
        return ESP_ERR_INVALID_STATE;
    }

    app_state_update_webdav_test(true, 0, "", "queued auto test upload", NULL);
    app_state_update_webdav_auto(true, false, false, "queued auto test upload", NULL);

    if (xTaskCreate(webdav_test_task, "webdav_test", WEBDAV_TEST_TASK_STACK_SIZE,
                    NULL, WEBDAV_TEST_TASK_PRIORITY, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_webdav_lock);
        s_test_running = false;
        s_auto_request = false;
        portEXIT_CRITICAL(&s_webdav_lock);
        app_state_update_webdav_test(false, 0, "", "test upload failed",
                                     "task create failed");
        app_state_update_webdav_auto(true, false, false, "auto test upload failed",
                                     "task create failed");
        return ESP_FAIL;
    }

    return ESP_OK;
}

void webdav_client_notify_config_changed(void)
{
    portENTER_CRITICAL(&s_webdav_lock);
    s_config_generation++;
    portEXIT_CRITICAL(&s_webdav_lock);
    backoff_clear_all();
    webdav_client_notify_ready_file();
}

void webdav_client_notify_ready_file(void)
{
    TaskHandle_t task = NULL;

    portENTER_CRITICAL(&s_webdav_lock);
    task = s_auto_task;
    portEXIT_CRITICAL(&s_webdav_lock);

    if (task) {
        xTaskNotifyGive(task);
    }
}

esp_err_t webdav_client_request_ready_upload(void)
{
    return webdav_client_request_ready_upload_internal(false, "queued ready upload");
}

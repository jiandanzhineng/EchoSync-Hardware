#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

typedef bool (*file_state_path_filter_t)(const char *path, void *ctx);
typedef void (*file_state_ready_callback_t)(void);

void file_state_start(void);
void file_state_register_ready_callback(file_state_ready_callback_t callback);
esp_err_t file_state_begin_recording(bool compressed, char *part_path, size_t part_path_size,
                                     char *ready_path, size_t ready_path_size);
esp_err_t file_state_finalize_recording(const char *part_path, const char *ready_path);
esp_err_t file_state_keep_partial(const char *part_path);
esp_err_t file_state_abort_recording(const char *part_path);
esp_err_t file_state_claim_next_ready(char *ready_path, size_t ready_path_size);
esp_err_t file_state_claim_next_ready_filtered(char *ready_path, size_t ready_path_size,
                                               file_state_path_filter_t should_skip,
                                               void *ctx);
bool file_state_has_ready_filtered(file_state_path_filter_t should_skip, void *ctx);
esp_err_t file_state_complete_upload_delete(const char *ready_path);
esp_err_t file_state_delete_oldest_ready(char *deleted_path, size_t deleted_path_size);
void file_state_release_upload(const char *ready_path);
bool file_state_is_recording_active(void);
bool file_state_is_recording_path(const char *path);
bool file_state_is_uploading_path(const char *path);

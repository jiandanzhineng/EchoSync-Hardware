#pragma once

#include "esp_err.h"

void webdav_client_start(void);
esp_err_t webdav_client_request_test_upload(void);
esp_err_t webdav_client_request_auto_test_upload(void);
void webdav_client_notify_config_changed(void);
void webdav_client_notify_ready_file(void);
esp_err_t webdav_client_request_ready_upload(void);

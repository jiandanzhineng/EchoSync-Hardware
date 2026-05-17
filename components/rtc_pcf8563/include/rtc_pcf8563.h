#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include "app_state.h"
#include "esp_err.h"

void rtc_pcf8563_start(void);
bool rtc_pcf8563_is_ready(void);
echo_time_source_t rtc_pcf8563_get_time_source(void);
esp_err_t rtc_pcf8563_get_time(struct tm *time, bool *valid);
esp_err_t rtc_pcf8563_get_unix_time(time_t *unix_time, bool *valid);
esp_err_t rtc_pcf8563_set_time(const struct tm *time, echo_time_source_t source);
esp_err_t rtc_pcf8563_set_unix_time(time_t unix_time, echo_time_source_t source);
bool rtc_pcf8563_format_timestamp(char *buffer, size_t buffer_size);

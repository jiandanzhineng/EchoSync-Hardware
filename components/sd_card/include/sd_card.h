#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

bool sd_card_is_inserted(void);
bool sd_card_is_mounted(void);
esp_err_t sd_card_lock(TickType_t timeout);
void sd_card_unlock(void);
esp_err_t sd_card_begin_session(TickType_t timeout);
void sd_card_end_session(void);
void sd_card_start(void);

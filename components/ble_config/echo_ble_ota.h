#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t echo_ble_ota_init(void);
void echo_ble_ota_subscribe(uint16_t conn, uint16_t attr, bool enabled);
void echo_ble_ota_disconnect(uint16_t conn);

#pragma once

#include <stdbool.h>

void status_led_set_enabled(bool enabled);
bool status_led_is_enabled(void);
void status_led_start(void);

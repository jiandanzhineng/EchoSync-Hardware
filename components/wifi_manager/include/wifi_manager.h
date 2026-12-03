#pragma once

#include <stdbool.h>

void wifi_manager_allow_upload(bool allow);
bool wifi_manager_recording_quiet(void);
void wifi_manager_start(void);
void wifi_manager_reload_from_store(void);

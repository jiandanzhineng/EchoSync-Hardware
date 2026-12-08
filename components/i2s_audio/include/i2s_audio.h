#pragma once

#include <stdbool.h>

void i2s_audio_start(void);
void i2s_audio_request_stop_for_sleep(void);
void i2s_audio_cancel_stop_for_sleep(void);
bool i2s_audio_is_stopped_for_sleep(void);
bool i2s_audio_encoding_opus(void);

void i2s_audio_pause_for_ota(bool pause);

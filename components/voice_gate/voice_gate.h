#pragma once
#include <stdbool.h>
#include <stdint.h>
// One instance owned by the recording consumer. All decisions use 20 ms frames.
bool voice_gate_reset(int rate);
bool voice_gate_update(const int16_t *pcm);
bool voice_gate_finished(void);

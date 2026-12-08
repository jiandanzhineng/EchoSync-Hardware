#pragma once

#include "esp_err.h"
#include "ogg_opus.h"

typedef struct {
    void *encoder;
    ogg_opus_t ogg;
    uint64_t samples;
    size_t pending;
    int16_t pcm[320] __attribute__((aligned(16)));
    uint8_t packet[2048] __attribute__((aligned(16)));
} opus_recording_t;

esp_err_t opus_recording_open(opus_recording_t *rec, FILE *file);
esp_err_t opus_recording_write(opus_recording_t *rec, const int32_t *samples, size_t count);
esp_err_t opus_recording_finish(opus_recording_t *rec);
void opus_recording_close(opus_recording_t *rec);

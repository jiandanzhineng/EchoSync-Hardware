#include "opus_recording.h"

#include <string.h>

#include "esp_opus_enc.h"
#include "esp_pm.h"
#include "esp_random.h"

/* The pinned VOIP encoder uses 6.5 ms of lookahead at 16 kHz. Ogg granules
 * and OpusHead pre-skip use 48 kHz units, independent of capture rate. */
enum { RATE = 16000, FRAME = 320, LOOKAHEAD = 104, PRESKIP = LOOKAHEAD * 3 };
static esp_pm_lock_handle_t s_encode_lock;

esp_err_t opus_recording_open(opus_recording_t *rec, FILE *file)
{
    esp_opus_enc_config_t config = ESP_OPUS_ENC_CONFIG_DEFAULT();
    config.sample_rate = RATE;
    config.channel = 1;
    config.bitrate = 32000;
    config.complexity = 1;

    rec->samples = rec->pending = 0;
    if (!s_encode_lock && esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "opus_encode", &s_encode_lock) != ESP_OK)
        return ESP_FAIL;
    int in_size = 0, out_size = 0;
    if (esp_opus_enc_open(&config, sizeof(config), &rec->encoder) != ESP_AUDIO_ERR_OK ||
        esp_opus_enc_get_frame_size(rec->encoder, &in_size, &out_size) != ESP_AUDIO_ERR_OK ||
        in_size != (int)sizeof(rec->pcm) || out_size <= 0 ||
        out_size > (int)sizeof(rec->packet) || !ogg_opus_open(&rec->ogg, file, esp_random(), PRESKIP) ||
        fflush(file) != 0) {
        opus_recording_close(rec);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t encode_pending(opus_recording_t *rec)
{
    esp_audio_enc_in_frame_t in = {.buffer = (uint8_t *)rec->pcm, .len = sizeof(rec->pcm)};
    esp_audio_enc_out_frame_t out = {.buffer = rec->packet, .len = sizeof(rec->packet)};
    if (esp_pm_lock_acquire(s_encode_lock) != ESP_OK) return ESP_FAIL;
    esp_audio_err_t result = esp_opus_enc_process(rec->encoder, &in, &out);
    esp_pm_lock_release(s_encode_lock);
    if (result != ESP_AUDIO_ERR_OK ||
        out.encoded_bytes != OGG_OPUS_PACKET_BYTES || !ogg_opus_append(&rec->ogg, rec->packet)) return ESP_FAIL;
    rec->pending = 0;
    return ESP_OK;
}

esp_err_t opus_recording_write(opus_recording_t *rec, const int32_t *samples, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        rec->pcm[rec->pending++] = (int16_t)samples[i];
        if (rec->pending == FRAME && encode_pending(rec) != ESP_OK) return ESP_FAIL;
    }
    rec->samples += count;
    return ESP_OK;
}

esp_err_t opus_recording_finish(opus_recording_t *rec)
{
    uint64_t final_granule = (rec->samples + LOOKAHEAD) * 3;
    while (rec->ogg.granule < final_granule) {
        memset(rec->pcm + rec->pending, 0, (FRAME - rec->pending) * sizeof(*rec->pcm));
        if (encode_pending(rec) != ESP_OK) return ESP_FAIL;
    }
    return ogg_opus_finish(&rec->ogg, final_granule) && fflush(rec->ogg.file) == 0 ? ESP_OK : ESP_FAIL;
}

void opus_recording_close(opus_recording_t *rec)
{
    if (rec->encoder) esp_opus_enc_close(rec->encoder);
    rec->encoder = NULL;
}

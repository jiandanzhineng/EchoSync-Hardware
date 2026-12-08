#include "i2s_audio.h"
#include "audio_dsp.h"
#include "opus_recording.h"
#include "voice_gate.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "app_state.h"
#include "config_store.h"
#include "wifi_manager.h"
#include "board_config.h"
#include "driver/i2s_std.h"
#include "esp_err.h"
#include "esp_log.h"
#include "file_state.h"
#include "sd_card.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "I2SAudio";
static atomic_bool s_encoding_opus;

bool i2s_audio_encoding_opus(void)
{
    return atomic_load(&s_encoding_opus);
}

#define AUDIO_SD_LOCK_TIMEOUT_MS 1000
#define AUDIO_SD_LOCK_MAX_WAIT_MS 8000
#define AUDIO_SD_LOCK_STOP_WAIT_MS 5000
#define AUDIO_SD_LOCK_STEP_MS 250
#define AUDIO_LEVEL_FULL_SCALE 32768U
#define AUDIO_AVERAGE_EMA_SHIFT 3
#define AUDIO_PEAK_DECAY_SHIFT 3
#define AUDIO_SOUND_DETECT_THRESHOLD_LEVEL 1200U
#define AUDIO_SOUND_DETECT_PEAK_THRESHOLD_LEVEL 3600U
#define AUDIO_SOUND_DETECT_HOLD_MS 400
#define AUDIO_WAV_SYNC_INTERVAL_MS 5000
#define AUDIO_AUTO_START_RETRY_MS 2000
#define AUDIO_TASK_STACK_SIZE 8192
#define AUDIO_RING_BUFFER_SIZE (384 * 1024)
#define AUDIO_PRODUCER_TASK_STACK 4096
#define AUDIO_PRODUCER_TASK_PRIO 6
#define AUDIO_CONSUMER_TASK_STACK (28 * 1024)
#define AUDIO_CONSUMER_TASK_PRIO 4
#define AUDIO_CONSUMER_CHUNK_SAMPLES 1024U
#define AUDIO_STARTUP_DISCARD_MS 500U
#define AUDIO_STARTUP_DISCARD_SAMPLES \
    ((s_pcm_rate * AUDIO_STARTUP_DISCARD_MS) / 1000U)

#if ECHO_FEATURE_I2S_AUDIO
typedef struct {
    FILE *file;
    uint64_t data_bytes;
    uint64_t clipped_samples;
    uint16_t peak_level;
    uint16_t average_level;
    TickType_t started_tick;
    TickType_t last_sync_tick;
    TickType_t last_sound_tick;
    char part_path[64];
    char ready_path[64];
    bool active;
    bool gated;
    bool compressed;
} audio_recording_t;

static uint32_t s_pcm_rate = AUDIO_I2S_SAMPLE_RATE_HZ;
static uint16_t s_pcm_bits = AUDIO_WAV_BITS_PER_SAMPLE;
static bool s_upload_window;
static int32_t *s_history;
static size_t s_history_pos, s_history_count;
static int32_t s_frame[480];
static int16_t s_vad_frame[480];
static size_t s_frame_fill;
static uint8_t s_current_profile;
static i2s_chan_handle_t s_rx_chan;
static int32_t s_i2s_read_buffer[AUDIO_READ_FRAME_COUNT];
static int32_t s_pcm_write_buffer[AUDIO_READ_FRAME_COUNT];
static int32_t s_consumer_samples[AUDIO_CONSUMER_CHUNK_SAMPLES];
static uint8_t s_wav_pack_buf[AUDIO_CONSUMER_CHUNK_SAMPLES * 3U];
static uint8_t s_ring_tail_bytes[sizeof(int32_t)];
static size_t s_ring_tail_len;
static audio_dsp_pipeline_t s_dsp;
/* The consumer owns this; do not put the Ogg/page work buffers on its stack. */
static opus_recording_t s_opus;
static audio_biquad_hpf_t s_vad_hpf;
static portMUX_TYPE s_audio_control_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_stop_for_sleep_requested;
static bool s_pause_for_ota;
static bool s_audio_consumer_created;
static bool s_stopped_for_sleep = true;
static StreamBufferHandle_t s_ring_buf;
static bool s_recording_active;
static uint64_t s_clipped_samples;
static uint16_t s_peak_level;
static uint16_t s_average_level;
static TickType_t s_last_sound_tick;
static bool s_producer_reset_requested;
static uint32_t s_startup_discard_remaining;

static void log_audio_task_stack_watermark(const char *reason)
{
    UBaseType_t watermark = uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGI(TAG, "Audio task stack watermark after %s: %lu",
             reason ? reason : "event",
             (unsigned long)watermark);
}

void i2s_audio_request_stop_for_sleep(void)
{
    portENTER_CRITICAL(&s_audio_control_lock);
    s_stop_for_sleep_requested = true;
    portEXIT_CRITICAL(&s_audio_control_lock);
}

void i2s_audio_cancel_stop_for_sleep(void)
{
    portENTER_CRITICAL(&s_audio_control_lock);
    s_stop_for_sleep_requested = false;
    s_stopped_for_sleep = false;
    portEXIT_CRITICAL(&s_audio_control_lock);
}

bool i2s_audio_is_stopped_for_sleep(void)
{
    bool stopped = false;

    portENTER_CRITICAL(&s_audio_control_lock);
    stopped = s_stopped_for_sleep;
    portEXIT_CRITICAL(&s_audio_control_lock);

    return stopped;
}

void i2s_audio_pause_for_ota(bool pause)
{
    portENTER_CRITICAL(&s_audio_control_lock);
    s_pause_for_ota = pause;
    if (pause) s_stopped_for_sleep = !s_audio_consumer_created;
    portEXIT_CRITICAL(&s_audio_control_lock);
}

static bool should_stop_for_sleep(void)
{
    bool requested = false;

    portENTER_CRITICAL(&s_audio_control_lock);
    requested = s_stop_for_sleep_requested || s_pause_for_ota;
    portEXIT_CRITICAL(&s_audio_control_lock);

    return requested;
}

static void set_stopped_for_sleep(bool stopped)
{
    portENTER_CRITICAL(&s_audio_control_lock);
    s_stopped_for_sleep = stopped;
    portEXIT_CRITICAL(&s_audio_control_lock);
}

static void write_le16(uint8_t *dst, uint16_t value)
{
    dst[0] = value & 0xff;
    dst[1] = (value >> 8) & 0xff;
}

static void write_le32(uint8_t *dst, uint32_t value)
{
    dst[0] = value & 0xff;
    dst[1] = (value >> 8) & 0xff;
    dst[2] = (value >> 16) & 0xff;
    dst[3] = (value >> 24) & 0xff;
}

static esp_err_t write_pcm_header(FILE *file, uint32_t bytes)
{
    const uint16_t bits = s_pcm_bits;
    const uint16_t block_align = bits / 8U;
    uint8_t header[44] = {0};
    memcpy(header, "RIFF", 4);
    write_le32(header + 4, 36U + bytes);
    memcpy(header + 8, "WAVEfmt ", 8);
    write_le32(header + 16, 16);
    write_le16(header + 20, 1);
    write_le16(header + 22, AUDIO_WAV_CHANNELS);
    write_le32(header + 24, s_pcm_rate);
    write_le32(header + 28, s_pcm_rate * block_align);
    write_le16(header + 32, block_align);
    write_le16(header + 34, bits);
    memcpy(header + 36, "data", 4);
    write_le32(header + 40, bytes);
    if (fseek(file, 0, SEEK_SET) || fwrite(header, 1, sizeof(header), file) != sizeof(header)) return ESP_FAIL;
    return fflush(file) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t audio_sd_lock_with_retry(uint32_t max_wait_ms)
{
    const TickType_t start_tick = xTaskGetTickCount();
    const TickType_t max_wait_ticks = pdMS_TO_TICKS(max_wait_ms);

    for (;;) {
        if (!app_state_sd_mounted()) {
            return ESP_ERR_INVALID_STATE;
        }
        if (sd_card_lock(pdMS_TO_TICKS(AUDIO_SD_LOCK_STEP_MS)) == ESP_OK) {
            return ESP_OK;
        }
        if (xTaskGetTickCount() - start_tick >= max_wait_ticks) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static uint16_t smoothed_average_level(uint16_t current_level, uint32_t chunk_average_level)
{
    if (chunk_average_level > UINT16_MAX) {
        chunk_average_level = UINT16_MAX;
    }
    if (current_level == 0) {
        return (uint16_t)chunk_average_level;
    }

    return (uint16_t)(((uint32_t)current_level * ((1U << AUDIO_AVERAGE_EMA_SHIFT) - 1U) +
                       chunk_average_level) >>
                      AUDIO_AVERAGE_EMA_SHIFT);
}

static uint16_t decayed_peak_level(uint16_t current_level, uint32_t chunk_peak_level)
{
    if (chunk_peak_level >= current_level) {
        return (uint16_t)chunk_peak_level;
    }
    if (current_level == 0) {
        return 0;
    }

    uint32_t decay = current_level >> AUDIO_PEAK_DECAY_SHIFT;
    if (decay == 0) {
        decay = 1;
    }

    return (uint16_t)(current_level > decay ? current_level - decay : 0);
}

static esp_err_t sync_open_wav_file_locked(FILE *file, uint32_t pcm_bytes)
{
    if (!file) {
        return ESP_ERR_INVALID_ARG;
    }

    long current_pos = ftell(file);
    if (current_pos < 0) {
        return ESP_FAIL;
    }

    esp_err_t err = write_pcm_header(file, pcm_bytes);
    if (err != ESP_OK) {
        return err;
    }

    if (fsync(fileno(file)) != 0) {
        return ESP_FAIL;
    }

    return fseek(file, current_pos, SEEK_SET) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t configure_i2s(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 256;

    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx_chan);
    if (err != ESP_OK) {
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_I2S_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                        I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = AUDIO_I2S_BCLK_GPIO,
            .ws = AUDIO_I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = AUDIO_I2S_DIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    std_cfg.slot_cfg.slot_mask = AUDIO_INMP441_SLOT_LEFT ? I2S_STD_SLOT_LEFT : I2S_STD_SLOT_RIGHT;

    err = i2s_channel_init_std_mode(s_rx_chan, &std_cfg);
    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "I2S ready: DIN=%d WS=%d BCLK=%d, %d Hz, %d-bit mono, %s slot",
             AUDIO_I2S_DIN_GPIO,
             AUDIO_I2S_WS_GPIO,
             AUDIO_I2S_BCLK_GPIO,
             AUDIO_I2S_SAMPLE_RATE_HZ,
             AUDIO_I2S_READ_BITS_PER_SAMPLE,
             AUDIO_INMP441_SLOT_LEFT ? "left" : "right");

    return ESP_OK;
}

static esp_err_t select_pcm_profile(bool compressed)
{
    const uint8_t profile = compressed ? 2 : config_store_pcm_profile();
    const audio_pcm_profile_spec_t spec = audio_dsp_get_profile_spec(profile);
    if (s_pcm_rate != spec.sample_rate_hz) {
        i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(spec.sample_rate_hz);
        esp_err_t err = i2s_channel_reconfig_std_clock(s_rx_chan, &clk);
        if (err != ESP_OK) return err;
        s_pcm_rate = spec.sample_rate_hz;
    }
    audio_dsp_init(&s_dsp, spec.profile);
    audio_biquad_hpf_init(&s_vad_hpf, spec.sample_rate_hz, AUDIO_DSP_HPF_VOICE_CUTOFF_HZ);
    s_pcm_bits = spec.bits_per_sample;
    s_current_profile = spec.profile;

    app_state_update_audio_config(true, spec.sample_rate_hz, spec.bits_per_sample,
                                  AUDIO_WAV_CHANNELS, "");
    app_state_update_audio_gain(spec.gain_q8);
    app_state_update_agc_enabled(0);
    app_state_update_agc_gain(AUDIO_GAIN_Q8_ONE);
    ESP_LOGI(TAG, "%s profile %u: %lu Hz, %u-bit, gain %lux, HPF %.0f Hz, %s",
             compressed ? "Opus" : "WAV", (unsigned)spec.profile,
             (unsigned long)spec.sample_rate_hz,
             (unsigned)spec.bits_per_sample,
             (unsigned long)(spec.gain_q8 / AUDIO_GAIN_Q8_ONE),
             spec.hpf_cutoff_hz,
             spec.is_raw_24bit ? "raw postprocess" : "soft-limited voice");
    return ESP_OK;
}

static esp_err_t open_segment(audio_recording_t *recording)
{
    esp_err_t err = sd_card_begin_session(pdMS_TO_TICKS(AUDIO_SD_LOCK_TIMEOUT_MS));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot start recording: SD session is unavailable");
        app_state_update_audio_error("SD session unavailable");
        return err;
    }


    err = file_state_begin_recording(recording->compressed, recording->part_path, sizeof(recording->part_path),
                                     recording->ready_path, sizeof(recording->ready_path));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot allocate recording state: %s", esp_err_to_name(err));
        app_state_update_audio_error("record path unavailable");
        sd_card_end_session();
        return err;
    }

    err = audio_sd_lock_with_retry(3000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to lock SD card for recording start: %s", esp_err_to_name(err));
        app_state_update_audio_error("SD lock failed");
        (void)file_state_abort_recording(recording->part_path);
        sd_card_end_session();
        return err;
    }

    recording->file = fopen(recording->part_path, "wb");
    if (!recording->file) {
        ESP_LOGE(TAG, "Failed to open %s: errno=%d", recording->part_path, errno);
        app_state_update_audio_error("open failed");
        sd_card_unlock();
        (void)file_state_abort_recording(recording->part_path);
        sd_card_end_session();
        return ESP_FAIL;
    }

    err = recording->compressed ? opus_recording_open(&s_opus, recording->file)
                                : write_pcm_header(recording->file, 0);
    if (err != ESP_OK) {
        int header_errno = errno;
        fclose(recording->file);
        recording->file = NULL;
        sd_card_unlock();

        bool reclaimed = false;
        char deleted_path[64] = {0};
        if (header_errno == ENOSPC) {
            esp_err_t reclaim_err = file_state_delete_oldest_ready(deleted_path,
                                                                   sizeof(deleted_path));
            if (reclaim_err == ESP_OK) {
                reclaimed = true;
            }
        }

        if (reclaimed) {
            err = audio_sd_lock_with_retry(3000);
            if (err != ESP_OK) {
                (void)file_state_abort_recording(recording->part_path);
                sd_card_end_session();
                app_state_update_audio_error("header reclaim lock failed");
                return err;
            }

            recording->file = fopen(recording->part_path, "wb");
            if (!recording->file) {
                sd_card_unlock();
                (void)file_state_abort_recording(recording->part_path);
                sd_card_end_session();
                app_state_update_audio_error("header reclaim open failed");
                return ESP_FAIL;
            }

            err = recording->compressed ? opus_recording_open(&s_opus, recording->file)
                                        : write_pcm_header(recording->file, 0);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to initialize audio file after reclaim");
                fclose(recording->file);
                recording->file = NULL;
                sd_card_unlock();
                (void)file_state_abort_recording(recording->part_path);
                sd_card_end_session();
                app_state_update_audio_error("header failed");
                return err;
            }

            ESP_LOGW(TAG, "Recovered SD space by deleting oldest ready file %s",
                     deleted_path[0] != '\0' ? deleted_path : "<unknown>");
        } else {
            ESP_LOGE(TAG, "Failed to initialize audio file");
            (void)file_state_abort_recording(recording->part_path);
            sd_card_end_session();
            app_state_update_audio_error("header failed");
            return ESP_FAIL;
        }
    }

    sd_card_unlock();

    atomic_store(&s_encoding_opus, recording->compressed);
    recording->started_tick = xTaskGetTickCount();
    recording->last_sync_tick = recording->started_tick;
    const uint32_t gain_q8 = app_state_audio_gain_q8();
    app_state_update_audio_started(recording->part_path);
    app_state_update_audio_sync((uint64_t)recording->last_sync_tick *
                                (uint64_t)portTICK_PERIOD_MS);
    ESP_LOGI(TAG, "Recording started: %s -> %s, gain=%lu.%02lux",
             recording->part_path,
             recording->ready_path,
             (unsigned long)(gain_q8 / AUDIO_GAIN_Q8_ONE),
             (unsigned long)(((gain_q8 % AUDIO_GAIN_Q8_ONE) * 100) / AUDIO_GAIN_Q8_ONE));
    log_audio_task_stack_watermark("recording start");

    return ESP_OK;
}

static size_t ring_recv_samples(int32_t *dst, size_t max_samples, TickType_t wait_ticks)
{
    if (!dst || max_samples == 0) {
        return 0;
    }

    uint8_t *dst_bytes = (uint8_t *)dst;
    size_t offset = 0;
    if (s_ring_tail_len > 0) {
        memcpy(dst_bytes, s_ring_tail_bytes, s_ring_tail_len);
        offset = s_ring_tail_len;
        s_ring_tail_len = 0;
    }

    const size_t max_read_bytes = max_samples * sizeof(int32_t) - offset;
    const size_t received = xStreamBufferReceive(s_ring_buf, dst_bytes + offset,
                                                 max_read_bytes, wait_ticks);
    const size_t total = offset + received;
    const size_t rem = total % sizeof(int32_t);
    if (rem > 0) {
        memcpy(s_ring_tail_bytes, dst_bytes + total - rem, rem);
        s_ring_tail_len = rem;
    }
    return total / sizeof(int32_t);
}

static esp_err_t write_packed_samples_locked(audio_recording_t *recording,
                                             const int32_t *samples,
                                             size_t sample_count)
{
    if (recording->compressed) {
        esp_err_t err = opus_recording_write(&s_opus, samples, sample_count);
        recording->data_bytes = s_opus.ogg.bytes;
        return err;
    }
    size_t offset = 0;
    while (offset < sample_count) {
        size_t chunk = sample_count - offset;
        if (chunk > AUDIO_CONSUMER_CHUNK_SAMPLES) {
            chunk = AUDIO_CONSUMER_CHUNK_SAMPLES;
        }
        const size_t bytes = audio_dsp_pack_samples(samples + offset, chunk,
                                                    s_pcm_bits, s_wav_pack_buf);
        const size_t written = fwrite(s_wav_pack_buf, 1, bytes, recording->file);
        recording->data_bytes += written;
        if (written != bytes) {
            return ESP_FAIL;
        }
        offset += chunk;
    }
    return ESP_OK;
}

static esp_err_t start_recording(audio_recording_t *recording)
{
    memset(recording, 0, sizeof(*recording));
    recording->gated = config_store_voice_only();
    recording->compressed = config_store_opus_enabled();
    esp_err_t err = select_pcm_profile(recording->compressed);
    if (err != ESP_OK) return err;
    s_frame_fill = s_history_pos = s_history_count = 0;
    if (recording->gated) {
        if (!s_history) {
            s_history = heap_caps_malloc(24000 * sizeof(int32_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (!s_history || !voice_gate_reset(s_pcm_rate)) return ESP_ERR_NO_MEM;
        audio_biquad_hpf_reset(&s_vad_hpf);
        ESP_LOGI(TAG, "Voice-only listening at %lu Hz (%u-bit)",
                 (unsigned long)s_pcm_rate, (unsigned)s_pcm_bits);
    }
    err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable I2S channel: %s", esp_err_to_name(err));
        return err;
    }
    recording->active = true;
    xStreamBufferReset(s_ring_buf);
    s_ring_tail_len = 0;
    portENTER_CRITICAL(&s_audio_control_lock);
    s_clipped_samples = 0;
    s_peak_level = 0;
    s_average_level = 0;
    s_last_sound_tick = 0;
    s_producer_reset_requested = true;
    portEXIT_CRITICAL(&s_audio_control_lock);
    s_recording_active = true;
    set_stopped_for_sleep(false);
    if (!recording->gated) {
        err = open_segment(recording);
        if (err != ESP_OK) {
            s_recording_active = recording->active = false;
            i2s_channel_disable(s_rx_chan);
            set_stopped_for_sleep(true);
            return err;
        }
    }
    return ESP_OK;
}

static void stop_recording(audio_recording_t *recording, const char *last_error)
{
    if (!recording->active) {
        return;
    }

    s_recording_active = false;
    vTaskDelay(pdMS_TO_TICKS(20));

    esp_err_t disable_err = i2s_channel_disable(s_rx_chan);
    if (!recording->file) {
        recording->active = false;
        set_stopped_for_sleep(should_stop_for_sleep());
        return;
    }
    esp_err_t write_err = ESP_OK;
    size_t tail_samples;
    while ((tail_samples = ring_recv_samples(s_consumer_samples, AUDIO_CONSUMER_CHUNK_SAMPLES, 0)) != 0) {
        if (write_err != ESP_OK) continue;
        if (recording->compressed && last_error && *last_error) continue;
        write_err = audio_sd_lock_with_retry(AUDIO_SD_LOCK_STOP_WAIT_MS);
        if (write_err == ESP_OK) {
            write_err = write_packed_samples_locked(recording, s_consumer_samples, tail_samples);
            sd_card_unlock();
        }
    }

    esp_err_t header_err = ESP_OK;
    esp_err_t file_state_err = ESP_OK;

    if (recording->file) {
        esp_err_t lock_err = audio_sd_lock_with_retry(AUDIO_SD_LOCK_STOP_WAIT_MS);
        if (lock_err == ESP_OK) {
            if (recording->compressed) {
                if (write_err == ESP_OK && (!last_error || !*last_error)) {
                    header_err = opus_recording_finish(&s_opus);
                    recording->data_bytes = s_opus.ogg.bytes;
                    if (header_err == ESP_OK && fsync(fileno(recording->file)) != 0) header_err = ESP_FAIL;
                }
            } else {
                header_err = write_pcm_header(recording->file, (uint32_t)recording->data_bytes);
            }
            if (fclose(recording->file) != 0 && header_err == ESP_OK) {
                header_err = ESP_FAIL;
            }
            recording->file = NULL;
            sd_card_unlock();
        } else {
            header_err = lock_err;
            fclose(recording->file);
            recording->file = NULL;
        }
    }
    if (recording->compressed) opus_recording_close(&s_opus);
    atomic_store(&s_encoding_opus, false);

    const bool clean_stop = disable_err == ESP_OK && write_err == ESP_OK &&
                            header_err == ESP_OK && (!last_error || last_error[0] == '\0');

    if (clean_stop) {
        file_state_err = file_state_finalize_recording(recording->part_path, recording->ready_path);
        app_state_update_audio_last_file(file_state_err == ESP_OK ? recording->ready_path : recording->part_path);
    } else {
        file_state_err = file_state_keep_partial(recording->part_path);
        app_state_update_audio_last_file(recording->part_path);
    }

    recording->active = false;
    recording->clipped_samples = s_clipped_samples;
    sd_card_end_session();

    if (disable_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to disable I2S channel: %s", esp_err_to_name(disable_err));
        app_state_update_audio_stopped(recording->data_bytes, esp_err_to_name(disable_err));
    } else if (write_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to flush remaining audio blocks: %s", esp_err_to_name(write_err));
        app_state_update_audio_stopped(recording->data_bytes, "flush write failed");
    } else if (header_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to finalize recording container");
        app_state_update_audio_stopped(recording->data_bytes, "finalize failed");
    } else if (file_state_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to update file state: %s", esp_err_to_name(file_state_err));
        app_state_update_audio_stopped(recording->data_bytes, "file state failed");
    } else {
        app_state_update_audio_stopped(recording->data_bytes, last_error);
    }

    if (!clean_stop) {
        portENTER_CRITICAL(&s_audio_control_lock);
        s_stop_for_sleep_requested = false;
        portEXIT_CRITICAL(&s_audio_control_lock);
    }

    ESP_LOGI(TAG, "Recording stopped: %s, %" PRIu64 " bytes %s (capture %u-bit), %" PRIu64 " overload samples",
             clean_stop && file_state_err == ESP_OK ? recording->ready_path : recording->part_path,
             recording->data_bytes, recording->compressed ? "Opus" : "PCM",
             (unsigned)s_pcm_bits,
             recording->clipped_samples);
    set_stopped_for_sleep(should_stop_for_sleep());
    log_audio_task_stack_watermark("recording stop");
}

static void finish_segment(audio_recording_t *recording)
{
    stop_recording(recording, "");
    if (app_state_usb_present() && !should_stop_for_sleep()) {
        s_upload_window = true;
        wifi_manager_allow_upload(true);
        ESP_LOGI(TAG, "Recording paused for upload: %s", recording->ready_path);
    }
}

static void maybe_rotate_recording(audio_recording_t *recording)
{
    if (!recording->file) return;

    const uint32_t audio_slice_seconds = app_state_audio_slice_seconds();
    if (audio_slice_seconds == 0) {
        return;
    }

    TickType_t now = xTaskGetTickCount();
    uint64_t elapsed_ms = (uint64_t)(now - recording->started_tick) * (uint64_t)portTICK_PERIOD_MS;
    uint64_t slice_ms = (uint64_t)audio_slice_seconds * 1000ULL;
    if (elapsed_ms < slice_ms) {
        return;
    }

    ESP_LOGI(TAG, "Rotating recording segment after %lu s: %s",
             (unsigned long)audio_slice_seconds, recording->part_path);
    log_audio_task_stack_watermark("rotate request");
    finish_segment(recording);
}

static void i2s_audio_producer_task(void *arg)
{
    (void)arg;

    while (1) {
        if (should_stop_for_sleep()) {
            // Consumer owns channel shutdown and WAV finalization.
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (!s_recording_active) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        bool do_reset = false;
        portENTER_CRITICAL(&s_audio_control_lock);
        if (s_producer_reset_requested) {
            s_producer_reset_requested = false;
            do_reset = true;
        }
        portEXIT_CRITICAL(&s_audio_control_lock);
        if (do_reset) {
            audio_dsp_reset(&s_dsp);
            s_startup_discard_remaining = AUDIO_STARTUP_DISCARD_SAMPLES;
        }

        size_t bytes_read = 0;
        esp_err_t err = i2s_channel_read(s_rx_chan, s_i2s_read_buffer,
                                         sizeof(s_i2s_read_buffer), &bytes_read, 100);
        if (err != ESP_OK) {
            if (err != ESP_ERR_TIMEOUT) {
                ESP_LOGE(TAG, "I2S read failed: %s", esp_err_to_name(err));
            }
            continue;
        }

        const size_t samples_read = bytes_read / sizeof(s_i2s_read_buffer[0]);
        if (samples_read == 0) {
            continue;
        }

        uint32_t chunk_peak_level = 0;
        uint64_t chunk_level_sum = 0;
        size_t out_samples = 0;

        for (size_t i = 0; i < samples_read; i++) {
            bool overloaded = false;
            uint32_t level = 0;
            const int32_t out_sample =
                audio_dsp_process_sample(&s_dsp, s_i2s_read_buffer[i], &overloaded, &level);
            if (s_startup_discard_remaining > 0) {
                s_startup_discard_remaining--;
                continue;
            }

            s_pcm_write_buffer[out_samples++] = out_sample;
            if (level > chunk_peak_level) {
                chunk_peak_level = level;
            }
            chunk_level_sum += level;
            if (overloaded) {
                portENTER_CRITICAL(&s_audio_control_lock);
                s_clipped_samples++;
                portEXIT_CRITICAL(&s_audio_control_lock);
            }
        }

        if (out_samples == 0) {
            continue;
        }

        uint32_t chunk_average_level = (uint32_t)(chunk_level_sum / out_samples);

        portENTER_CRITICAL(&s_audio_control_lock);
        s_peak_level = decayed_peak_level(s_peak_level, chunk_peak_level);
        s_average_level = smoothed_average_level(s_average_level, chunk_average_level);

        const TickType_t now = xTaskGetTickCount();
        const uint32_t detect_scale = s_dsp.spec.is_raw_24bit ? 3U : 1U;
        const bool sound_triggered =
            (chunk_average_level * detect_scale) >= AUDIO_SOUND_DETECT_THRESHOLD_LEVEL ||
            (chunk_peak_level * detect_scale) >= AUDIO_SOUND_DETECT_PEAK_THRESHOLD_LEVEL;
        if (sound_triggered) {
            s_last_sound_tick = now;
        }
        portEXIT_CRITICAL(&s_audio_control_lock);

        const size_t pcm_bytes = out_samples * sizeof(s_pcm_write_buffer[0]);
        size_t sent = xStreamBufferSend(s_ring_buf, s_pcm_write_buffer, pcm_bytes,
                                         pdMS_TO_TICKS(1000));
        if (sent != pcm_bytes) {
            ESP_LOGW(TAG, "Ring buffer full: dropped %u bytes", (unsigned)(pcm_bytes - sent));
        }
    }
}

static void write_samples(audio_recording_t *recording, const int32_t *samples, size_t sample_count)
{
    if (sample_count == 0) {
        return;
    }

    const TickType_t now = xTaskGetTickCount();
    const bool sync = now - recording->last_sync_tick >= pdMS_TO_TICKS(AUDIO_WAV_SYNC_INTERVAL_MS);
    esp_err_t err = audio_sd_lock_with_retry(AUDIO_SD_LOCK_MAX_WAIT_MS);
    if (err == ESP_OK) {
        err = write_packed_samples_locked(recording, samples, sample_count);
        if (err == ESP_OK && sync) {
            err = recording->compressed ?
                (fflush(recording->file) == 0 && fsync(fileno(recording->file)) == 0 ? ESP_OK : ESP_FAIL) :
                sync_open_wav_file_locked(recording->file, (uint32_t)recording->data_bytes);
        }
        sd_card_unlock();
    }
    if (err != ESP_OK) {
        stop_recording(recording, "audio write or sync failed");
        return;
    }
    if (sync) {
        recording->last_sync_tick = now;
        app_state_update_audio_sync((uint64_t)now * portTICK_PERIOD_MS);
    }

    uint64_t clipped = 0;
    uint16_t peak = 0;
    uint16_t average = 0;
    TickType_t sound_tick = 0;

    portENTER_CRITICAL(&s_audio_control_lock);
    clipped = s_clipped_samples;
    peak = s_peak_level;
    average = s_average_level;
    sound_tick = s_last_sound_tick;
    portEXIT_CRITICAL(&s_audio_control_lock);

    bool sound_detected = (sound_tick != 0 &&
                           now - sound_tick <= pdMS_TO_TICKS(AUDIO_SOUND_DETECT_HOLD_MS));

    app_state_update_audio_progress(recording->data_bytes, (uint32_t)clipped,
                                    peak, average, sound_detected);
}

static void drain_and_write_chunk(audio_recording_t *recording)
{
    size_t received_samples = ring_recv_samples(s_consumer_samples, AUDIO_CONSUMER_CHUNK_SAMPLES,
                                                pdMS_TO_TICKS(100));
    if (received_samples == 0) {
        return;
    }

    write_samples(recording, s_consumer_samples, received_samples);
}

static void consume_voice_frame(audio_recording_t *recording)
{
    const size_t samples = s_pcm_rate / 50;
    size_t got = ring_recv_samples(s_frame + s_frame_fill, samples - s_frame_fill,
                                   pdMS_TO_TICKS(100));
    s_frame_fill += got;
    if (s_frame_fill != samples) return;
    s_frame_fill = 0;

    if (s_pcm_bits == 24U) {
        for (size_t i = 0; i < samples; i++) {
            s_vad_frame[i] = audio_dsp_raw24_to_vad_pcm16(&s_vad_hpf, s_frame[i]);
        }
    } else {
        for (size_t i = 0; i < samples; i++) {
            s_vad_frame[i] = (int16_t)s_frame[i];
        }
    }

    bool trigger = voice_gate_update(s_vad_frame);
    if (recording->file) {
        write_samples(recording, s_frame, samples);
        if (recording->active && voice_gate_finished()) finish_segment(recording);
        return;
    }

    // The one-second history is exactly 50 frames, so a frame never straddles its end.
    memcpy(s_history + s_history_pos, s_frame, samples * sizeof(int32_t));
    s_history_pos = (s_history_pos + samples) % s_pcm_rate;
    if (s_history_count < s_pcm_rate) s_history_count += samples;
    if (!trigger) return;
    if (open_segment(recording) != ESP_OK) {
        stop_recording(recording, "voice file open failed");
        return;
    }
    size_t oldest = (s_history_pos + s_pcm_rate - s_history_count) % s_pcm_rate;
    size_t first = s_pcm_rate - oldest;
    if (first > s_history_count) first = s_history_count;
    write_samples(recording, s_history + oldest, first);
    if (recording->active && first < s_history_count) {
        write_samples(recording, s_history, s_history_count - first);
    }
    ESP_LOGI(TAG, "Voice trigger, %u ms pre-roll", (unsigned)(s_history_count * 1000 / s_pcm_rate));
}

static void i2s_audio_task(void *arg)
{
    (void)arg;
    audio_recording_t recording = {0};
    TickType_t last_start_attempt_tick = 0;

    TickType_t last_profile_check = 0;
    static echo_app_status_t upload_status;
    log_audio_task_stack_watermark("task start");

    while (1) {
        if (should_stop_for_sleep()) {
            if (recording.active) {
                stop_recording(&recording, "");
            } else {
                set_stopped_for_sleep(true);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (s_upload_window) {
            app_state_get(&upload_status);
            bool done = strcmp(upload_status.webdav_last_delete_target, recording.ready_path) == 0 &&
                        strcmp(upload_status.webdav_last_delete_result, "deleted local file") == 0;
            if (!done && app_state_usb_present() &&
                !wifi_manager_upload_timed_out()) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            wifi_manager_allow_upload(false);
            s_upload_window = false;
        }
        if (!recording.active) {
            if (!wifi_manager_recording_quiet()) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            TickType_t now = xTaskGetTickCount();
            bool should_attempt_start = app_state_audio_ready() &&
                                        app_state_sd_mounted() &&
                                        (last_start_attempt_tick == 0 ||
                                         now - last_start_attempt_tick >=
                                             pdMS_TO_TICKS(AUDIO_AUTO_START_RETRY_MS));
            if (should_attempt_start) {
                last_start_attempt_tick = now;
                if (start_recording(&recording) == ESP_OK) {
                    last_start_attempt_tick = 0;
                }
            }
        }

        if (recording.active) {
            bool changed = recording.gated != config_store_voice_only();
            if (!recording.file) changed |= recording.compressed != config_store_opus_enabled();
            if (recording.gated && !recording.file && xTaskGetTickCount() - last_profile_check >= pdMS_TO_TICKS(1000)) {
                last_profile_check = xTaskGetTickCount();
                changed |= !recording.compressed && s_current_profile != config_store_pcm_profile();
            }
            if (changed) {
                if (recording.file) finish_segment(&recording);
                else stop_recording(&recording, "");
                continue;
            }
            if (recording.gated) consume_voice_frame(&recording);
            else drain_and_write_chunk(&recording);
            maybe_rotate_recording(&recording);
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}
#endif

void i2s_audio_start(void)
{
#if ECHO_FEATURE_I2S_AUDIO
    app_state_update_audio_config(false, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_WAV_BITS_PER_SAMPLE,
                                  AUDIO_WAV_CHANNELS, "initializing");
    audio_dsp_init(&s_dsp, CONFIG_STORE_PCM_PROFILE_MIN);
    audio_biquad_hpf_init(&s_vad_hpf, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_DSP_HPF_VOICE_CUTOFF_HZ);

    esp_err_t err = configure_i2s();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S init failed: %s", esp_err_to_name(err));
        app_state_update_audio_config(false, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_WAV_BITS_PER_SAMPLE,
                                      AUDIO_WAV_CHANNELS, esp_err_to_name(err));
        return;
    }

    uint8_t *ring_buf_storage = heap_caps_malloc(AUDIO_RING_BUFFER_SIZE,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    StaticStreamBuffer_t *ring_buf_ctrl = heap_caps_malloc(sizeof(StaticStreamBuffer_t),
                                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ring_buf_storage && ring_buf_ctrl) {
        s_ring_buf = xStreamBufferCreateStatic(AUDIO_RING_BUFFER_SIZE, sizeof(int32_t),
                                                ring_buf_storage, ring_buf_ctrl);
    }
    if (!s_ring_buf) {
        ESP_LOGE(TAG, "Failed to create PSRAM ring buffer, falling back");
        s_ring_buf = xStreamBufferCreate(AUDIO_RING_BUFFER_SIZE, sizeof(int32_t));
    }
    if (!s_ring_buf) {
        ESP_LOGE(TAG, "Failed to create ring buffer");
        app_state_update_audio_config(false, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_WAV_BITS_PER_SAMPLE,
                                      AUDIO_WAV_CHANNELS, "ring buffer failed");
        return;
    }

    ESP_LOGI(TAG, "PSRAM ring buffer created: %u bytes", (unsigned)AUDIO_RING_BUFFER_SIZE);

    const bool producer_ready = xTaskCreate(i2s_audio_producer_task, "i2s_prod",
                    AUDIO_PRODUCER_TASK_STACK, NULL, AUDIO_PRODUCER_TASK_PRIO, NULL) == pdPASS;
    const bool consumer_ready = producer_ready && xTaskCreate(i2s_audio_task, "i2s_cons",
                    AUDIO_CONSUMER_TASK_STACK, NULL, AUDIO_CONSUMER_TASK_PRIO, NULL) == pdPASS;
    portENTER_CRITICAL(&s_audio_control_lock);
    s_audio_consumer_created = consumer_ready;
    portEXIT_CRITICAL(&s_audio_control_lock);
    if (!consumer_ready) ESP_LOGE(TAG, "Failed to create I2S tasks");
    app_state_update_audio_config(consumer_ready, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_WAV_BITS_PER_SAMPLE,
                                  AUDIO_WAV_CHANNELS, consumer_ready ? "" : "task create failed");
#else
    ESP_LOGI(TAG, "I2S audio is disabled");
#endif
}

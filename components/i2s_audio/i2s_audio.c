#include "i2s_audio.h"
#include "voice_gate.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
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
#define AUDIO_RING_BUFFER_SIZE (256 * 1024)
#define AUDIO_PRODUCER_TASK_STACK 4096
#define AUDIO_PRODUCER_TASK_PRIO 6
#define AUDIO_CONSUMER_TASK_STACK 8192
#define AUDIO_CONSUMER_TASK_PRIO 4
#define AUDIO_CONSUMER_READ_BUF_SIZE 4096
#define AUDIO_HPF_CUTOFF_HZ 80.0
#define AUDIO_STARTUP_DISCARD_MS 500U
#define AUDIO_STARTUP_DISCARD_SAMPLES \
    ((s_pcm_rate * AUDIO_STARTUP_DISCARD_MS) / 1000U)
#define AUDIO_PI 3.14159265358979323846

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
} audio_recording_t;

static uint32_t s_pcm_rate = AUDIO_I2S_SAMPLE_RATE_HZ;
static bool s_upload_window;
static int16_t *s_history;
static size_t s_history_pos, s_history_count;
static int16_t s_frame[480];
static size_t s_frame_fill;
static uint8_t s_current_profile;
static i2s_chan_handle_t s_rx_chan;
static int32_t s_i2s_read_buffer[AUDIO_READ_FRAME_COUNT];
static int16_t s_pcm_write_buffer[AUDIO_READ_FRAME_COUNT];
static portMUX_TYPE s_audio_control_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_stop_for_sleep_requested;
static bool s_stopped_for_sleep = true;
static StreamBufferHandle_t s_ring_buf;
static bool s_recording_active;
static uint64_t s_clipped_samples;
static uint16_t s_peak_level;
static uint16_t s_average_level;
static TickType_t s_last_sound_tick;
static uint32_t s_profile_gain_q8 = 2U * AUDIO_GAIN_Q8_ONE;
static double s_hpf_b0 = 1.0;
static double s_hpf_b1;
static double s_hpf_b2;
static double s_hpf_a1;
static double s_hpf_a2;
static double s_hpf_z1;
static double s_hpf_z2;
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

static bool should_stop_for_sleep(void)
{
    bool requested = false;

    portENTER_CRITICAL(&s_audio_control_lock);
    requested = s_stop_for_sleep_requested;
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
    uint8_t header[44] = {0};
    memcpy(header, "RIFF", 4);
    write_le32(header + 4, 36U + bytes);
    memcpy(header + 8, "WAVEfmt ", 8);
    write_le32(header + 16, 16);
    write_le16(header + 20, 1);
    write_le16(header + 22, 1);
    write_le32(header + 24, s_pcm_rate);
    write_le32(header + 28, s_pcm_rate * 2);
    write_le16(header + 32, 2);
    write_le16(header + 34, 16);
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

static void audio_hpf_init_coeffs(uint32_t sample_rate_hz, double cutoff_hz)
{
    const double omega = tan(AUDIO_PI * cutoff_hz / (double)sample_rate_hz);
    const double k = omega * omega;
    const double sqrt2_omega = 1.4142135623730950488 * omega;
    const double norm = 1.0 / (1.0 + sqrt2_omega + k);

    s_hpf_b0 = norm;
    s_hpf_b1 = -2.0 * norm;
    s_hpf_b2 = norm;
    s_hpf_a1 = 2.0 * (k - 1.0) * norm;
    s_hpf_a2 = (1.0 - sqrt2_omega + k) * norm;
}

static int32_t audio_hpf_process_sample(int32_t raw_pcm)
{
    const double x = (double)raw_pcm;
    const double y = s_hpf_b0 * x + s_hpf_z1;
    s_hpf_z1 = s_hpf_b1 * x - s_hpf_a1 * y + s_hpf_z2;
    s_hpf_z2 = s_hpf_b2 * x - s_hpf_a2 * y;

    if (y > (double)INT16_MAX) {
        return INT16_MAX;
    }
    if (y < (double)INT16_MIN) {
        return INT16_MIN;
    }
    return (int32_t)(y >= 0.0 ? (y + 0.5) : (y - 0.5));
}

// Half-depth low shelf for voice. At 16 kHz the one-pole corner is ~340 Hz.
static int32_t voice_shelf(int32_t pcm)
{
    static int32_t low_q8;
    low_q8 += (pcm * 256 - low_q8) / 8;
    return pcm - low_q8 / 512;
}

static int32_t inmp441_raw_pcm16(int32_t sample)
{
    return sample >> (AUDIO_I2S_READ_BITS_PER_SAMPLE - AUDIO_WAV_BITS_PER_SAMPLE);
}

static int16_t apply_pcm16_gain(int32_t pcm, uint32_t gain_q8, bool *clipped)
{
    const int64_t scaled = ((int64_t)pcm * gain_q8) / AUDIO_GAIN_Q8_ONE;

    if (scaled > INT16_MAX) {
        *clipped = true;
        return INT16_MAX;
    }
    if (scaled < INT16_MIN) {
        *clipped = true;
        return INT16_MIN;
    }

    return (int16_t)scaled;
}

static uint32_t pcm16_abs_level(int16_t sample)
{
    if (sample == INT16_MIN) {
        return AUDIO_LEVEL_FULL_SCALE;
    }

    return (uint32_t)(sample < 0 ? -sample : sample);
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

static esp_err_t select_pcm_profile(void)
{
    uint8_t profile = config_store_pcm_profile();
    uint32_t rate = profile <= 2 ? 16000U : 24000U;
    uint32_t gain = (profile % 2 ? 2U : 3U) * AUDIO_GAIN_Q8_ONE;
    if (s_pcm_rate != rate) {
        i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
        esp_err_t err = i2s_channel_reconfig_std_clock(s_rx_chan, &clk);
        if (err != ESP_OK) return err;
        s_pcm_rate = rate;
        audio_hpf_init_coeffs(rate, AUDIO_HPF_CUTOFF_HZ);
    }
    app_state_update_audio_config(true, rate, 16, 1, "");
    s_current_profile = profile;
    s_profile_gain_q8 = gain;
    app_state_update_audio_gain(gain);
    app_state_update_agc_enabled(0);
    app_state_update_agc_gain(AUDIO_GAIN_Q8_ONE);
    ESP_LOGI(TAG, "PCM profile %u: %lu Hz, gain %lux, AGC off", profile, (unsigned long)rate,
             (unsigned long)(gain / AUDIO_GAIN_Q8_ONE));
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


    err = file_state_begin_recording(recording->part_path, sizeof(recording->part_path),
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

    err = write_pcm_header(recording->file, 0);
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

            err = write_pcm_header(recording->file, 0);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to write WAV header after reclaim");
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
            ESP_LOGE(TAG, "Failed to write WAV header");
            (void)file_state_abort_recording(recording->part_path);
            sd_card_end_session();
            app_state_update_audio_error("header failed");
            return ESP_FAIL;
        }
    }

    sd_card_unlock();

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

static esp_err_t start_recording(audio_recording_t *recording)
{
    memset(recording, 0, sizeof(*recording));
    recording->gated = config_store_voice_only();
    esp_err_t err = select_pcm_profile();
    if (err != ESP_OK) return err;
    s_frame_fill = s_history_pos = s_history_count = 0;
    if (recording->gated) {
        if (!s_history) s_history = heap_caps_malloc(24000 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_history || !voice_gate_reset(s_pcm_rate)) return ESP_ERR_NO_MEM;
        ESP_LOGI(TAG, "Voice-only listening at %lu Hz", (unsigned long)s_pcm_rate);
    }
    err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable I2S channel: %s", esp_err_to_name(err));
        return err;
    }
    recording->active = true;
    xStreamBufferReset(s_ring_buf);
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
    int16_t tail[512];
    size_t bytes;
    while ((bytes = xStreamBufferReceive(s_ring_buf, tail, sizeof(tail), 0)) != 0) {
        if (write_err != ESP_OK) continue;
        write_err = audio_sd_lock_with_retry(AUDIO_SD_LOCK_STOP_WAIT_MS);
        if (write_err == ESP_OK) {
            size_t written = fwrite(tail, 1, bytes, recording->file);
            recording->data_bytes += written;
            if (written != bytes) write_err = ESP_FAIL;
            sd_card_unlock();
        }
    }

    esp_err_t header_err = ESP_OK;
    esp_err_t file_state_err = ESP_OK;

    if (recording->file) {
        esp_err_t lock_err = audio_sd_lock_with_retry(AUDIO_SD_LOCK_STOP_WAIT_MS);
        if (lock_err == ESP_OK) {
            header_err = write_pcm_header(recording->file, (uint32_t)recording->data_bytes);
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
        ESP_LOGE(TAG, "Failed to finalize WAV header");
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

    ESP_LOGI(TAG, "Recording stopped: %s, %" PRIu64 " bytes PCM, %" PRIu64 " clipped samples",
             clean_stop && file_state_err == ESP_OK ? recording->ready_path : recording->part_path,
             recording->data_bytes,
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
        ESP_LOGI(TAG, "PCM paused for upload: %s", recording->ready_path);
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
            s_hpf_z1 = 0.0;
            s_hpf_z2 = 0.0;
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
            const int32_t raw_pcm = inmp441_raw_pcm16(s_i2s_read_buffer[i]);
            const int32_t filtered_pcm = voice_shelf(audio_hpf_process_sample(raw_pcm));
            if (s_startup_discard_remaining > 0) {
                s_startup_discard_remaining--;
                continue;
            }

            bool clipped = false;
            const int16_t out_sample = apply_pcm16_gain(filtered_pcm, s_profile_gain_q8, &clipped);
            s_pcm_write_buffer[out_samples++] = out_sample;

            uint32_t level = pcm16_abs_level(out_sample);
            if (level > chunk_peak_level) {
                chunk_peak_level = level;
            }
            chunk_level_sum += level;
            if (clipped) {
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
        const bool sound_triggered = chunk_average_level >= AUDIO_SOUND_DETECT_THRESHOLD_LEVEL ||
                                     chunk_peak_level >= AUDIO_SOUND_DETECT_PEAK_THRESHOLD_LEVEL;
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

static void write_samples(audio_recording_t *recording, const int16_t *pcm, size_t received)
{
    const TickType_t now = xTaskGetTickCount();
    const bool sync = now - recording->last_sync_tick >= pdMS_TO_TICKS(AUDIO_WAV_SYNC_INTERVAL_MS);
    esp_err_t err = audio_sd_lock_with_retry(AUDIO_SD_LOCK_MAX_WAIT_MS);
    if (err == ESP_OK) {
        size_t written = fwrite(pcm, 1, received, recording->file);
        recording->data_bytes += written;
        if (written != received) err = ESP_FAIL;
        if (err == ESP_OK && sync) err = sync_open_wav_file_locked(recording->file, (uint32_t)recording->data_bytes);
        sd_card_unlock();
    }
    if (err != ESP_OK) {
        stop_recording(recording, "PCM write or sync failed");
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
    int16_t local_buf[AUDIO_CONSUMER_READ_BUF_SIZE / sizeof(int16_t)];
    size_t received = xStreamBufferReceive(s_ring_buf, local_buf, sizeof(local_buf),
                                           pdMS_TO_TICKS(100));
    if (received == 0 || received % sizeof(int16_t) != 0) {
        return;
    }

    write_samples(recording, local_buf, received);
}

static void consume_voice_frame(audio_recording_t *recording)
{
    const size_t samples = s_pcm_rate / 50;
    size_t bytes = xStreamBufferReceive(s_ring_buf, s_frame + s_frame_fill,
                                        (samples - s_frame_fill) * sizeof(int16_t), pdMS_TO_TICKS(100));
    s_frame_fill += bytes / sizeof(int16_t);
    if (s_frame_fill != samples) return;
    s_frame_fill = 0;
    bool trigger = voice_gate_update(s_frame);
    if (recording->file) {
        write_samples(recording, s_frame, samples * sizeof(int16_t));
        if (recording->active && voice_gate_finished()) finish_segment(recording);
        return;
    }

    // The one-second history is exactly 50 frames, so a frame never straddles its end.
    memcpy(s_history + s_history_pos, s_frame, samples * sizeof(int16_t));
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
    write_samples(recording, s_history + oldest, first * sizeof(int16_t));
    if (recording->active && first < s_history_count) {
        write_samples(recording, s_history, (s_history_count - first) * sizeof(int16_t));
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
            if (recording.gated && !recording.file && xTaskGetTickCount() - last_profile_check >= pdMS_TO_TICKS(1000)) {
                last_profile_check = xTaskGetTickCount();
                changed |= s_current_profile != config_store_pcm_profile();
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
    audio_hpf_init_coeffs(AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_HPF_CUTOFF_HZ);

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
        s_ring_buf = xStreamBufferCreateStatic(AUDIO_RING_BUFFER_SIZE, 1,
                                                ring_buf_storage, ring_buf_ctrl);
    }
    if (!s_ring_buf) {
        ESP_LOGE(TAG, "Failed to create PSRAM ring buffer, falling back");
        s_ring_buf = xStreamBufferCreate(AUDIO_RING_BUFFER_SIZE, 1);
    }
    if (!s_ring_buf) {
        ESP_LOGE(TAG, "Failed to create ring buffer");
        app_state_update_audio_config(false, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_WAV_BITS_PER_SAMPLE,
                                      AUDIO_WAV_CHANNELS, "ring buffer failed");
        return;
    }

    ESP_LOGI(TAG, "PSRAM ring buffer created: %u bytes", (unsigned)AUDIO_RING_BUFFER_SIZE);

    app_state_update_audio_config(true, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_WAV_BITS_PER_SAMPLE,
                                  AUDIO_WAV_CHANNELS, "");

    if (xTaskCreate(i2s_audio_producer_task, "i2s_prod", AUDIO_PRODUCER_TASK_STACK,
                    NULL, AUDIO_PRODUCER_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create I2S producer task");
    }

    if (xTaskCreate(i2s_audio_task, "i2s_cons", AUDIO_CONSUMER_TASK_STACK,
                    NULL, AUDIO_CONSUMER_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create I2S consumer task");
        app_state_update_audio_config(false, AUDIO_I2S_SAMPLE_RATE_HZ, AUDIO_WAV_BITS_PER_SAMPLE,
                                      AUDIO_WAV_CHANNELS, "task create failed");
    }
#else
    ESP_LOGI(TAG, "I2S audio is disabled");
#endif
}

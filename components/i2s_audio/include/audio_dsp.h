#pragma once

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_DSP_PI 3.14159265358979323846
#define AUDIO_DSP_GAIN_Q8_ONE 256U

/* 16-bit profiles (1..4): remove coat-pocket/footstep rumble before gain. */
#define AUDIO_DSP_HPF_VOICE_CUTOFF_HZ 160.0
/* 24-bit profiles (5..6): DC-blocking only so full audible band stays intact for post-processing. */
#define AUDIO_DSP_HPF_RAW_CUTOFF_HZ 20.0
/* Gentle -6 dB low shelf corner for 16-bit voice profiles. */
#define AUDIO_DSP_VOICE_SHELF_HZ 340.0

/* Soft-knee limiter for 16-bit output:
 * Bit-exact linear up to -3 dBFS (23170 / 32767), then smooth rational compression
 * approaching +/-32767 asymptotically so coat-pocket peaks never flat-top clip.
 */
#define AUDIO_DSP_SOFT_LIMIT_KNEE 23170.0
#define AUDIO_DSP_PCM16_MAX 32767.0
#define AUDIO_DSP_PCM16_MIN (-32768.0)
#define AUDIO_DSP_PCM24_MAX 8388607
#define AUDIO_DSP_PCM24_MIN (-8388608)

typedef struct {
    uint8_t profile;
    uint32_t sample_rate_hz;
    uint16_t bits_per_sample;
    uint32_t gain_q8;
    double hpf_cutoff_hz;
    bool apply_voice_shelf;
    bool is_raw_24bit;
} audio_pcm_profile_spec_t;

typedef struct {
    double b0;
    double b1;
    double b2;
    double a1;
    double a2;
    double z1;
    double z2;
} audio_biquad_hpf_t;

typedef struct {
    audio_pcm_profile_spec_t spec;
    audio_biquad_hpf_t hpf;
    double shelf_low;
    double shelf_alpha;
} audio_dsp_pipeline_t;

static inline audio_pcm_profile_spec_t audio_dsp_get_profile_spec(uint8_t profile)
{
    audio_pcm_profile_spec_t spec;
    switch (profile) {
    case 2:
        spec.profile = 2;
        spec.sample_rate_hz = 16000U;
        spec.bits_per_sample = 16U;
        spec.gain_q8 = 3U * AUDIO_DSP_GAIN_Q8_ONE;
        spec.hpf_cutoff_hz = AUDIO_DSP_HPF_VOICE_CUTOFF_HZ;
        spec.apply_voice_shelf = true;
        spec.is_raw_24bit = false;
        break;
    case 3:
        spec.profile = 3;
        spec.sample_rate_hz = 24000U;
        spec.bits_per_sample = 16U;
        spec.gain_q8 = 2U * AUDIO_DSP_GAIN_Q8_ONE;
        spec.hpf_cutoff_hz = AUDIO_DSP_HPF_VOICE_CUTOFF_HZ;
        spec.apply_voice_shelf = true;
        spec.is_raw_24bit = false;
        break;
    case 4:
        spec.profile = 4;
        spec.sample_rate_hz = 24000U;
        spec.bits_per_sample = 16U;
        spec.gain_q8 = 3U * AUDIO_DSP_GAIN_Q8_ONE;
        spec.hpf_cutoff_hz = AUDIO_DSP_HPF_VOICE_CUTOFF_HZ;
        spec.apply_voice_shelf = true;
        spec.is_raw_24bit = false;
        break;
    case 5:
        spec.profile = 5;
        spec.sample_rate_hz = 16000U;
        spec.bits_per_sample = 24U;
        spec.gain_q8 = 1U * AUDIO_DSP_GAIN_Q8_ONE;
        spec.hpf_cutoff_hz = AUDIO_DSP_HPF_RAW_CUTOFF_HZ;
        spec.apply_voice_shelf = false;
        spec.is_raw_24bit = true;
        break;
    case 6:
        spec.profile = 6;
        spec.sample_rate_hz = 24000U;
        spec.bits_per_sample = 24U;
        spec.gain_q8 = 1U * AUDIO_DSP_GAIN_Q8_ONE;
        spec.hpf_cutoff_hz = AUDIO_DSP_HPF_RAW_CUTOFF_HZ;
        spec.apply_voice_shelf = false;
        spec.is_raw_24bit = true;
        break;
    case 1:
    default:
        spec.profile = 1;
        spec.sample_rate_hz = 16000U;
        spec.bits_per_sample = 16U;
        spec.gain_q8 = 2U * AUDIO_DSP_GAIN_Q8_ONE;
        spec.hpf_cutoff_hz = AUDIO_DSP_HPF_VOICE_CUTOFF_HZ;
        spec.apply_voice_shelf = true;
        spec.is_raw_24bit = false;
        break;
    }
    return spec;
}

static inline void audio_biquad_hpf_init(audio_biquad_hpf_t *hpf,
                                         uint32_t sample_rate_hz,
                                         double cutoff_hz)
{
    const double omega = tan(AUDIO_DSP_PI * cutoff_hz / (double)sample_rate_hz);
    const double k = omega * omega;
    const double sqrt2_omega = 1.4142135623730950488 * omega;
    const double norm = 1.0 / (1.0 + sqrt2_omega + k);

    hpf->b0 = norm;
    hpf->b1 = -2.0 * norm;
    hpf->b2 = norm;
    hpf->a1 = 2.0 * (k - 1.0) * norm;
    hpf->a2 = (1.0 - sqrt2_omega + k) * norm;
    hpf->z1 = 0.0;
    hpf->z2 = 0.0;
}

static inline void audio_biquad_hpf_reset(audio_biquad_hpf_t *hpf)
{
    hpf->z1 = 0.0;
    hpf->z2 = 0.0;
}

static inline double audio_biquad_hpf_step(audio_biquad_hpf_t *hpf, double x)
{
    const double y = hpf->b0 * x + hpf->z1;
    hpf->z1 = hpf->b1 * x - hpf->a1 * y + hpf->z2;
    hpf->z2 = hpf->b2 * x - hpf->a2 * y;
    return y;
}

static inline void audio_dsp_init(audio_dsp_pipeline_t *pipeline, uint8_t profile)
{
    pipeline->spec = audio_dsp_get_profile_spec(profile);
    audio_biquad_hpf_init(&pipeline->hpf,
                          pipeline->spec.sample_rate_hz,
                          pipeline->spec.hpf_cutoff_hz);
    pipeline->shelf_low = 0.0;
    pipeline->shelf_alpha =
        1.0 - exp(-2.0 * AUDIO_DSP_PI * AUDIO_DSP_VOICE_SHELF_HZ /
                  (double)pipeline->spec.sample_rate_hz);
}

static inline void audio_dsp_reset(audio_dsp_pipeline_t *pipeline)
{
    audio_biquad_hpf_reset(&pipeline->hpf);
    pipeline->shelf_low = 0.0;
}

static inline int32_t audio_dsp_inmp441_raw24(int32_t i2s_word)
{
    /* INMP441 places signed 24-bit MSB-aligned in 32-bit I2S Philips word. */
    return i2s_word >> 8;
}

static inline int16_t audio_dsp_soft_limit_pcm16(double x)
{
    const double ax = fabs(x);
    double limited;
    if (ax <= AUDIO_DSP_SOFT_LIMIT_KNEE) {
        limited = x;
    } else {
        const double headroom = AUDIO_DSP_PCM16_MAX - AUDIO_DSP_SOFT_LIMIT_KNEE;
        const double excess = ax - AUDIO_DSP_SOFT_LIMIT_KNEE;
        const double mag = AUDIO_DSP_SOFT_LIMIT_KNEE +
                           headroom * (excess / (headroom + excess));
        limited = x >= 0.0 ? mag : -mag;
    }

    if (limited > AUDIO_DSP_PCM16_MAX) {
        return INT16_MAX;
    }
    if (limited < AUDIO_DSP_PCM16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)(limited >= 0.0 ? (limited + 0.5) : (limited - 0.5));
}

static inline int32_t audio_dsp_process_sample(audio_dsp_pipeline_t *pipeline,
                                               int32_t i2s_word,
                                               bool *overloaded,
                                               uint32_t *meter_abs_16)
{
    if (overloaded) {
        *overloaded = false;
    }

    const int32_t raw24 = audio_dsp_inmp441_raw24(i2s_word);
    double y = audio_biquad_hpf_step(&pipeline->hpf, (double)raw24);

    if (pipeline->spec.is_raw_24bit) {
        int64_t rounded = (int64_t)(y >= 0.0 ? (y + 0.5) : (y - 0.5));
        if (rounded > AUDIO_DSP_PCM24_MAX) {
            rounded = AUDIO_DSP_PCM24_MAX;
            if (overloaded) {
                *overloaded = true;
            }
        } else if (rounded < AUDIO_DSP_PCM24_MIN) {
            rounded = AUDIO_DSP_PCM24_MIN;
            if (overloaded) {
                *overloaded = true;
            }
        }
        const int32_t out24 = (int32_t)rounded;
        if (meter_abs_16) {
            const uint32_t abs24 = (out24 == AUDIO_DSP_PCM24_MIN)
                                       ? (uint32_t)8388608U
                                       : (uint32_t)(out24 < 0 ? -out24 : out24);
            const uint32_t scaled16 = abs24 >> 8;
            *meter_abs_16 = scaled16 > 32768U ? 32768U : scaled16;
        }
        return out24;
    }

    if (pipeline->spec.apply_voice_shelf) {
        pipeline->shelf_low += pipeline->shelf_alpha * (y - pipeline->shelf_low);
        y -= 0.5 * pipeline->shelf_low;
    }

    /* Convert 24-bit scale (256 * 16-bit) to 16-bit with profile gain_q8. */
    const double scaled16 = y * ((double)pipeline->spec.gain_q8 / (256.0 * 256.0));
    if (overloaded && (scaled16 > AUDIO_DSP_PCM16_MAX || scaled16 < AUDIO_DSP_PCM16_MIN)) {
        *overloaded = true;
    }

    const int16_t out16 = audio_dsp_soft_limit_pcm16(scaled16);
    if (meter_abs_16) {
        *meter_abs_16 = (out16 == INT16_MIN)
                            ? 32768U
                            : (uint32_t)(out16 < 0 ? -out16 : out16);
    }
    return (int32_t)out16;
}

static inline int16_t audio_dsp_raw24_to_vad_pcm16(audio_biquad_hpf_t *vad_hpf,
                                                   int32_t sample24)
{
    const double filtered = audio_biquad_hpf_step(vad_hpf, (double)sample24);
    /* Match Profile 2/4 (3x gain) sensitivity for WebRTC VAD without altering recorded audio. */
    return audio_dsp_soft_limit_pcm16(filtered * (3.0 / 256.0));
}

static inline size_t audio_dsp_pack_samples(const int32_t *samples,
                                            size_t count,
                                            uint16_t bits_per_sample,
                                            uint8_t *dst)
{
    size_t pos = 0;
    if (bits_per_sample == 24U) {
        for (size_t i = 0; i < count; i++) {
            int32_t v = samples[i];
            if (v > AUDIO_DSP_PCM24_MAX) {
                v = AUDIO_DSP_PCM24_MAX;
            } else if (v < AUDIO_DSP_PCM24_MIN) {
                v = AUDIO_DSP_PCM24_MIN;
            }
            const uint32_t u = (uint32_t)v;
            dst[pos++] = (uint8_t)(u & 0xFFU);
            dst[pos++] = (uint8_t)((u >> 8) & 0xFFU);
            dst[pos++] = (uint8_t)((u >> 16) & 0xFFU);
        }
        return pos;
    }

    for (size_t i = 0; i < count; i++) {
        int32_t v = samples[i];
        if (v > INT16_MAX) {
            v = INT16_MAX;
        } else if (v < INT16_MIN) {
            v = INT16_MIN;
        }
        const uint16_t u = (uint16_t)(int16_t)v;
        dst[pos++] = (uint8_t)(u & 0xFFU);
        dst[pos++] = (uint8_t)((u >> 8) & 0xFFU);
    }
    return pos;
}

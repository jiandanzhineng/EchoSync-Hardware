#include "voice_gate.h"
#include "webrtc/common_audio/vad/include/webrtc_vad.h"

static VadInst *vad;
static int stride, recent, silent_frames;
static int warmup, noise_q8, prev_sample;

bool voice_gate_reset(int rate)
{
    if (rate != 16000 && rate != 24000) return false;
    if (!vad && WebRtcVad_Create(&vad) != 0) return false;
    stride = rate / 8000;
    recent = silent_frames = prev_sample = 0;
    warmup = 40;
    noise_q8 = 0;
    return WebRtcVad_Init(vad) == 0 && WebRtcVad_set_mode(vad, 1) == 0;
}

bool voice_gate_update(const int16_t *pcm)
{
    int16_t mono[160];
    int variation = 0;
    for (int i = 0; i < 160; ++i) {
        int sum = 0;
        for (int j = 0; j < stride; ++j) sum += *pcm++;
        mono[i] = sum / stride;
        int delta = mono[i] - prev_sample;
        variation += delta < 0 ? -delta : delta;
        prev_sample = mono[i];
    }
    bool voiced = WebRtcVad_Process(vad, 8000, mono, 160) == 1;
    // Track the local high-frequency noise floor. Initial ambient frames also
    // allow WebRTC's adaptive model to settle after the I2S clock restarts.
    int level = variation * 16 / 10;
    if (warmup > 0) {
        noise_q8 += (level - noise_q8) / (41 - warmup);
        --warmup;
        return false;
    }
    int divisor = level < noise_q8 ? 16 : 800;
    noise_q8 += (level - noise_q8) / divisor;
    voiced = voiced && level > noise_q8 + noise_q8 / 2 + 256;
    recent = ((recent << 1) | voiced) & 0xff;
    if (voiced) silent_frames = 0;
    else if (silent_frames < 150) ++silent_frames;
    return __builtin_popcount((unsigned)recent) >= 5;
}

bool voice_gate_finished(void) { return silent_frames >= 150; }

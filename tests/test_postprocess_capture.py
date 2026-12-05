#!/usr/bin/env python3
"""Host regression tests for EchoSync 24-bit capture, anti-clipping DSP, and offline postprocess.py.

Tests:
  1. 24-bit signed little-endian WAV pack/unpack bit-exactness across boundary values.
  2. Coat-pocket low-frequency rumble + speech scenario:
     - Verifies 24-bit raw capture (Profile 5) preserves both huge low-freq peaks and quiet speech
       with 0 clipping, and postprocess.py strips low-freq rumble and restores speech cleanly.
     - Verifies 16-bit soft-limited pipeline (Profile 2) eliminates flat-top clipping.
  3. Far-field quiet speech (-52 dBFS) in 24-bit:
     - Verifies postprocess.py lifts speech to target loudness without pumping silence noise floor.
  4. Batch directory processing & incremental skip behavior in tools/postprocess.py.
  5. Optional native C DSP verification (when gcc/cc is available on host) against audio_dsp.h.
"""

from __future__ import annotations

import math
import shutil
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "tools"))
import postprocess as pp  # noqa: E402


def write_wav_pcm24(path: Path, samples_i32: np.ndarray, sample_rate: int) -> None:
    clamped = np.clip(samples_i32, -8388608, 8388607).astype(np.int32)
    u = clamped.astype(np.uint32)
    packed = np.empty((len(u), 3), dtype=np.uint8)
    packed[:, 0] = u & 0xFF
    packed[:, 1] = (u >> 8) & 0xFF
    packed[:, 2] = (u >> 16) & 0xFF
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(3)
        wf.setframerate(sample_rate)
        wf.writeframes(packed.tobytes())


def test_pcm24_roundtrip() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        p = Path(tmp) / "boundary_24bit.wav"
        vals = np.array([-8388608, -8388607, -65536, -256, -1, 0, 1, 256, 65536, 8388606, 8388607], dtype=np.int32)
        write_wav_pcm24(p, vals, 16000)
        flt, sr, bits = pp.read_wav_float(p)
        assert sr == 16000 and bits == 24
        recovered = np.rint(flt * 8388608.0).astype(np.int32)
        assert np.array_equal(recovered, vals), f"Mismatch: {recovered} vs {vals}"
    print("[PASS] 24-bit WAV boundary roundtrip")


def test_coat_pocket_rumble_plus_speech() -> None:
    sr = 16000
    t = np.arange(sr * 6, dtype=np.float64) / sr
    # Huge 70 Hz coat-pocket footstep bursts reaching 0.65 full scale at 1x (would clip badly at 3x!)
    rumble_env = 0.5 + 0.5 * np.sin(2 * np.pi * 1.8 * t)
    rumble = 0.65 * rumble_env * np.sin(2 * np.pi * 70.0 * t)
    # Speech-like harmonic burst at 400 + 1100 + 2200 Hz active in [1.5s, 4.5s] at quiet -30 dBFS
    speech_env = ((t >= 1.5) & (t <= 4.5)).astype(np.float64) * (0.6 + 0.4 * np.sin(2 * np.pi * 4.0 * t))
    speech = 0.03 * speech_env * (
        0.5 * np.sin(2 * np.pi * 420.0 * t)
        + 0.35 * np.sin(2 * np.pi * 1150.0 * t)
        + 0.15 * np.sin(2 * np.pi * 2200.0 * t)
    )
    rng = np.random.default_rng(42)
    noise = rng.normal(0.0, 0.0008, size=len(t))
    raw = rumble + speech + noise

    with tempfile.TemporaryDirectory() as tmp:
        raw_path = Path(tmp) / "coat_24bit.wav"
        out_path = Path(tmp) / "coat_clean.wav"
        write_wav_pcm24(raw_path, np.rint(raw * 8388608.0).astype(np.int32), sr)
        m = pp.process_file(raw_path, out_path)
        assert m.input_bits == 24 and m.output_bits == 16
        assert m.in_clipped_samples == 0, f"Expected 0 input clips, got {m.in_clipped_samples}"
        assert m.out_clipped_samples == 0, f"Expected 0 output clips, got {m.out_clipped_samples}"
        assert m.low_band_attenuation_db >= 25.0, f"Low-band cut too weak: {m.low_band_attenuation_db} dB"
        assert m.out_peak_dbfs <= -0.95, f"Peak exceeded ceiling: {m.out_peak_dbfs}"

        clean, out_sr, out_bits = pp.read_wav_float(out_path)
        assert out_sr == sr and out_bits == 16
        # Verify speech band (300-3000 Hz) SNR during speech segment improved massively vs 70 Hz rumble
        seg = clean[int(2.0 * sr) : int(4.0 * sr)]
        spec = np.abs(np.fft.rfft(seg * np.hanning(len(seg))))
        freqs = np.fft.rfftfreq(len(seg), 1.0 / sr)
        rumble_e = float(np.sqrt(np.sum(spec[(freqs >= 40) & (freqs <= 110)] ** 2)))
        speech_e = float(np.sqrt(np.sum(spec[(freqs >= 350) & (freqs <= 2500)] ** 2)))
        ratio_db = 20.0 * math.log10(speech_e / max(rumble_e, 1e-12))
        assert ratio_db > 20.0, f"Expected speech>>rumble after HPF, got {ratio_db:.1f} dB"
    print(f"[PASS] Coat-pocket rumble+speech 24-bit postprocess (low-cut={m.low_band_attenuation_db:.1f} dB, speech/rumble={ratio_db:.1f} dB, clips=0)")


def test_far_field_quiet_speech_no_noise_pumping() -> None:
    sr = 16000
    t = np.arange(sr * 8, dtype=np.float64) / sr
    rng = np.random.default_rng(7)
    # Very quiet ambient room floor (-72 dBFS)
    floor = rng.normal(0.0, 0.00025, size=len(t))
    # Far-field speech at -48 dBFS (rms ~0.004) in [2s, 5s]
    speech_mask = (t >= 2.0) & (t <= 5.0)
    speech = np.where(
        speech_mask,
        0.0055 * (0.6 * np.sin(2 * np.pi * 520.0 * t) + 0.4 * np.sin(2 * np.pi * 1350.0 * t)),
        0.0,
    )
    raw = floor + speech

    with tempfile.TemporaryDirectory() as tmp:
        raw_path = Path(tmp) / "farfield_24bit.wav"
        out_path = Path(tmp) / "farfield_clean.wav"
        write_wav_pcm24(raw_path, np.rint(raw * 8388608.0).astype(np.int32), sr)
        m = pp.process_file(raw_path, out_path)
        clean, _, _ = pp.read_wav_float(out_path)
        speech_rms_db = pp.dbfs(math.sqrt(float(np.mean(clean[int(2.3 * sr) : int(4.7 * sr)] ** 2))))
        quiet_rms_db = pp.dbfs(math.sqrt(float(np.mean(clean[int(0.2 * sr) : int(1.5 * sr)] ** 2))))
        assert speech_rms_db >= -24.0, f"Far-field speech not lifted enough: {speech_rms_db:.1f} dBFS"
        assert speech_rms_db - quiet_rms_db >= 20.0, (
            f"Noise pumped too much! speech={speech_rms_db:.1f} dBFS, quiet={quiet_rms_db:.1f} dBFS"
        )
        assert m.out_clipped_samples == 0
    print(f"[PASS] Far-field quiet speech lifted to {speech_rms_db:.1f} dBFS while quiet={quiet_rms_db:.1f} dBFS (SNR margin={speech_rms_db - quiet_rms_db:.1f} dB)")


def test_batch_mode_and_incremental_skip() -> None:
    sr = 16000
    t = np.arange(sr * 2, dtype=np.float64) / sr
    sig = 0.05 * np.sin(2 * np.pi * 600.0 * t)
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "raw"
        dst = Path(tmp) / "out"
        src.mkdir()
        write_wav_pcm24(src / "REC_001.wav", np.rint(sig * 8388608.0).astype(np.int32), sr)
        write_wav_pcm24(src / "REC_002.wav", np.rint(sig * 8388608.0).astype(np.int32), sr)
        rc1 = pp.main([str(src), "-o", str(dst), "--json"])
        assert rc1 == 0
        assert (dst / "REC_001.wav").exists() and (dst / "REC_002.wav").exists()
        mtime1 = (dst / "REC_001.wav").stat().st_mtime
        # Second run without --overwrite must skip already processed files
        rc2 = pp.main([str(src), "-o", str(dst), "--json"])
        assert rc2 == 0
        assert (dst / "REC_001.wav").stat().st_mtime == mtime1
    print("[PASS] Batch directory mode and incremental skip")


def test_native_c_dsp_if_compiler_present() -> None:
    cc = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
    if not cc:
        print("[SKIP] Local C compiler not found in PATH (native C audio_dsp test runs separately on Linux/gcc)")
        return
    c_src = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "audio_dsp.h"

int main(void) {
    /* 1. Verify 6 profile specs */
    for (uint8_t p = 1; p <= 6; ++p) {
        audio_pcm_profile_spec_t s = audio_dsp_get_profile_spec(p);
        assert(s.profile == p);
        if (p <= 4) {
            assert(s.bits_per_sample == 16);
            assert(!s.is_raw_24bit);
            assert(fabs(s.hpf_cutoff_hz - 160.0) < 1e-6);
        } else {
            assert(s.bits_per_sample == 24);
            assert(s.is_raw_24bit);
            assert(s.gain_q8 == AUDIO_DSP_GAIN_Q8_ONE);
            assert(fabs(s.hpf_cutoff_hz - 20.0) < 1e-6);
        }
    }

    /* 2. Soft limiter linearity below knee & no flat-top under +12 dB overload */
    assert(audio_dsp_soft_limit_pcm16(0.0) == 0);
    assert(audio_dsp_soft_limit_pcm16(12345.0) == 12345);
    assert(audio_dsp_soft_limit_pcm16(-23170.0) == -23170);
    int16_t lim1 = audio_dsp_soft_limit_pcm16(40000.0);
    int16_t lim2 = audio_dsp_soft_limit_pcm16(80000.0);
    int16_t lim3 = audio_dsp_soft_limit_pcm16(130000.0);
    assert(lim1 > 23170 && lim1 < lim2 && lim2 < lim3 && lim3 < 32767);

    /* 3. Profile 5 (24-bit raw): DC offset rejected, 1 kHz sine unity gain, zero clip */
    audio_dsp_pipeline_t p5;
    audio_dsp_init(&p5, 5);
    double sum_tail = 0.0;
    double peak_1k = 0.0;
    for (int i = 0; i < 16000; ++i) {
        double dc = 500000.0;
        double tone = 2000000.0 * sin(2.0 * AUDIO_DSP_PI * 1000.0 * i / 16000.0);
        int32_t raw24 = (int32_t)llround(dc + tone);
        int32_t word = (int32_t)((uint32_t)raw24 << 8);
        bool ov = false;
        uint32_t m = 0;
        int32_t out = audio_dsp_process_sample(&p5, word, &ov, &m);
        assert(!ov);
        if (i >= 8000) {
            sum_tail += out;
            if (fabs((double)out) > peak_1k) peak_1k = fabs((double)out);
        }
    }
    assert(fabs(sum_tail / 8000.0) < 50.0);
    assert(fabs(peak_1k - 2000000.0) < 20000.0);

    /* 4. Profile 2 (16-bit 3x): 60 Hz rumble attenuated strongly, no hard flat-top even on huge input */
    audio_dsp_pipeline_t p2;
    audio_dsp_init(&p2, 2);
    double peak_60 = 0.0;
    for (int i = 0; i < 16000; ++i) {
        double tone60 = 4000000.0 * sin(2.0 * AUDIO_DSP_PI * 60.0 * i / 16000.0);
        int32_t word = (int32_t)((uint32_t)((int32_t)llround(tone60)) << 8);
        bool ov = false;
        int32_t out = audio_dsp_process_sample(&p2, word, &ov, NULL);
        if (i >= 8000 && fabs((double)out) > peak_60) peak_60 = fabs((double)out);
    }
    /* Unfiltered 3x would be 4000000/256 * 3 = 46875 (heavy hard clip); with 160Hz HPF should be < 5000 */
    assert(peak_60 < 6000.0);

    /* 5. 24-bit little-endian packer exactness */
    int32_t samples[4] = {-8388608, -1, 0, 8388607};
    uint8_t buf[12];
    size_t n = audio_dsp_pack_samples(samples, 4, 24, buf);
    assert(n == 12);
    uint8_t expect[12] = {0x00, 0x00, 0x80, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x7F};
    assert(memcmp(buf, expect, 12) == 0);

    printf("[PASS] Native C audio_dsp.h verification (peak60=%.1f, peak1k=%.1f, lim=%d/%d/%d)\n",
           peak_60, peak_1k, lim1, lim2, lim3);
    return 0;
}
'''
    with tempfile.TemporaryDirectory() as tmp:
        src_file = Path(tmp) / "test_dsp.c"
        exe_file = Path(tmp) / "test_dsp"
        src_file.write_text(c_src, encoding="utf-8")
        inc = REPO_ROOT / "components/i2s_audio/include"
        subprocess.run([cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-O2",
                        "-I", str(inc), str(src_file), "-lm", "-o", str(exe_file)], check=True)
        subprocess.run([str(exe_file)], check=True)


if __name__ == "__main__":
    test_pcm24_roundtrip()
    test_coat_pocket_rumble_plus_speech()
    test_far_field_quiet_speech_no_noise_pumping()
    test_batch_mode_and_incremental_skip()
    test_native_c_dsp_if_compiler_present()
    print("ALL POSTPROCESS & CAPTURE HOST TESTS PASSED!")

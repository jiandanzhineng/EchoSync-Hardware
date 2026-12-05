#!/usr/bin/env python3
"""Offline speech post-processing pipeline for EchoSync 24-bit and 16-bit WAV captures.

Pipeline:
  1. Read 16-bit / 24-bit / 32-bit linear PCM WAV without precision loss.
  2. Zero-phase 4th-order Butterworth high-pass filter (default 150 Hz) to strip
     coat-pocket footsteps, wind, and handling rumble.
  3. Gentle percentile-based spectral Wiener denoising (preserves natural timbre,
     avoids metallic/musical artifacts).
  4. Noise-aware speech dynamic leveler (lifts quiet far-field speech up to
     target loudness without pumping room noise during pauses).
  5. Smooth soft-knee limiter capped at -1 dBFS -> zero flat-top clipping in 16-bit WAV.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys
import time
import wave
from dataclasses import asdict, dataclass
from pathlib import Path

import numpy as np
from scipy.signal import butter, sosfiltfilt, stft, istft


@dataclass
class ProcessMetrics:
    input_path: str
    output_path: str
    sample_rate: int
    input_bits: int
    output_bits: int
    duration_sec: float
    in_peak_dbfs: float
    in_rms_dbfs: float
    in_clipped_samples: int
    out_peak_dbfs: float
    out_rms_dbfs: float
    out_clipped_samples: int
    low_band_attenuation_db: float
    estimated_noise_dbfs: float
    median_speech_gain_db: float


def dbfs(val: float) -> float:
    return 20.0 * math.log10(max(float(val), 1e-12))


def read_wav_float(path: Path) -> tuple[np.ndarray, int, int]:
    """Read 16/24/32-bit linear PCM WAV into float64 normalized to [-1.0, 1.0]."""
    with wave.open(str(path), "rb") as wf:
        channels = wf.getnchannels()
        sampwidth = wf.getsampwidth()
        sample_rate = wf.getframerate()
        nframes = wf.getnframes()
        raw = wf.readframes(nframes)

    if nframes == 0:
        return np.zeros(0, dtype=np.float64), sample_rate, sampwidth * 8

    if sampwidth == 2:
        data = np.frombuffer(raw, dtype="<i2").astype(np.float64) / 32768.0
    elif sampwidth == 3:
        b = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3)
        # Sign-extend 24-bit little-endian into signed int32
        u32 = (
            b[:, 0].astype(np.int32)
            | (b[:, 1].astype(np.int32) << 8)
            | (b[:, 2].astype(np.int32) << 16)
        )
        signed = np.where(u32 >= 0x800000, u32 - 0x1000000, u32)
        data = signed.astype(np.float64) / 8388608.0
    elif sampwidth == 4:
        data = np.frombuffer(raw, dtype="<i4").astype(np.float64) / 2147483648.0
    else:
        raise ValueError(f"Unsupported WAV sample width: {sampwidth} bytes in {path}")

    if channels > 1:
        data = data.reshape(-1, channels).mean(axis=1)

    return data, sample_rate, sampwidth * 8


def write_wav_pcm16(path: Path, samples: np.ndarray, sample_rate: int) -> None:
    """Atomically write normalized float samples to mono 16-bit PCM WAV."""
    path.parent.mkdir(parents=True, exist_ok=True)
    clipped = np.clip(samples, -1.0, 32767.0 / 32768.0)
    pcm16 = np.rint(clipped * 32768.0).clip(-32768, 32767).astype("<i2")
    tmp_path = path.with_name(path.name + ".tmp")
    with wave.open(str(tmp_path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sample_rate)
        wf.writeframes(pcm16.tobytes())
    os.replace(tmp_path, path)


def count_clipped_samples(samples: np.ndarray, bits: int) -> int:
    if len(samples) == 0:
        return 0
    if bits == 24:
        thresh = 8388606.0 / 8388608.0
    else:
        thresh = 32766.0 / 32768.0
    return int(np.sum(np.abs(samples) >= thresh))


def band_energy_db(samples: np.ndarray, sample_rate: int, f_hi: float) -> float:
    if len(samples) < 64:
        return -120.0
    n = min(len(samples), sample_rate * 30)
    spec = np.abs(np.fft.rfft(samples[:n] * np.hanning(n)))
    freqs = np.fft.rfftfreq(n, d=1.0 / sample_rate)
    mask = (freqs >= 20.0) & (freqs <= f_hi)
    if not np.any(mask):
        return -120.0
    energy = float(np.sqrt(np.mean(spec[mask] ** 2)))
    return dbfs(energy / max(n, 1))


def apply_highpass(samples: np.ndarray, sample_rate: int, cutoff_hz: float) -> np.ndarray:
    if cutoff_hz <= 0.0 or len(samples) < 32:
        return samples.copy()
    nyquist = 0.5 * sample_rate
    wn = min(max(cutoff_hz / nyquist, 1e-4), 0.95)
    sos = butter(4, wn, btype="highpass", output="sos")
    return sosfiltfilt(sos, samples)


def apply_gentle_denoise(samples: np.ndarray, sample_rate: int, strength: float) -> np.ndarray:
    """Gentle stationary Wiener spectral denoiser that avoids robotic artifacts."""
    strength = float(np.clip(strength, 0.0, 1.0))
    if strength <= 0.0 or len(samples) < 1024:
        return samples

    nperseg = 512 if sample_rate <= 16000 else 768
    noverlap = (nperseg * 3) // 4
    _, _, Zxx = stft(samples, fs=sample_rate, window="hann",
                     nperseg=nperseg, noverlap=noverlap, padded=True, boundary="zeros")
    mag = np.abs(Zxx)
    if mag.shape[1] < 8:
        return samples

    # Robust noise profile: 15th percentile per frequency bin across frames
    noise_mag = np.percentile(mag, 15, axis=1, keepdims=True)
    # Over-subtraction factor scaled by strength
    alpha = 0.8 + 1.4 * strength
    noise_pow = (noise_mag * alpha) ** 2
    sig_pow = mag ** 2
    snr_post = sig_pow / np.maximum(noise_pow, 1e-18)
    # Smooth Wiener gain with conservative gain floor to keep speech natural
    gain_floor = max(0.15, 1.0 - 0.82 * strength)
    gain = np.maximum((snr_post - 1.0) / np.maximum(snr_post, 1e-12), gain_floor)

    # Light temporal & spectral smoothing suppresses musical tones
    if gain.shape[1] >= 3:
        gain = 0.25 * np.roll(gain, 1, axis=1) + 0.5 * gain + 0.25 * np.roll(gain, -1, axis=1)
        gain[:, 0] = gain[:, 1]
        gain[:, -1] = gain[:, -2]
    if gain.shape[0] >= 3:
        gain = 0.2 * np.roll(gain, 1, axis=0) + 0.6 * gain + 0.2 * np.roll(gain, -1, axis=0)

    _, out = istft(Zxx * gain, fs=sample_rate, window="hann",
                   nperseg=nperseg, noverlap=noverlap, boundary=True)
    return out[: len(samples)]


def apply_noise_aware_leveler(
    samples: np.ndarray,
    sample_rate: int,
    target_dbfs: float = -18.0,
    max_gain_db: float = 30.0,
    min_gain_db: float = -12.0,
    noise_margin_db: float = 7.0,
) -> tuple[np.ndarray, float, float]:
    """Lift quiet speech toward target_dbfs without pumping ambient silence."""
    if len(samples) == 0:
        return samples, -120.0, 0.0

    frame_len = max(int(round(sample_rate * 0.020)), 1)  # 20 ms frames
    hop = max(frame_len // 2, 1)                         # 10 ms hop
    n_frames = max(1, (len(samples) - frame_len) // hop + 1)

    frame_rms = np.empty(n_frames, dtype=np.float64)
    for i in range(n_frames):
        seg = samples[i * hop : i * hop + frame_len]
        frame_rms[i] = math.sqrt(float(np.mean(seg * seg)) + 1e-18)

    noise_rms = max(float(np.percentile(frame_rms, 20)), 1e-5)
    speech_thresh = noise_rms * (10.0 ** (noise_margin_db / 20.0))

    target_lin = 10.0 ** (target_dbfs / 20.0)
    max_gain = 10.0 ** (max_gain_db / 20.0)
    min_gain = 10.0 ** (min_gain_db / 20.0)

    # Smooth speech activity probability in [0, 1] per frame
    ratio_db = 20.0 * np.log10(np.maximum(frame_rms, 1e-9) / max(speech_thresh, 1e-9))
    activity = 1.0 / (1.0 + np.exp(-0.8 * ratio_db))

    # Desired gain: speech frames target target_lin; quiet frames hold conservative floor
    idle_gain = min(max(1.0, 0.25 * target_lin / max(speech_thresh, 1e-6)), min(max_gain, 3.0))
    speech_gain = np.clip(target_lin / np.maximum(frame_rms, speech_thresh * 0.5), min_gain, max_gain)
    desired_gain = idle_gain * (1.0 - activity) + speech_gain * activity

    # Fast attack (15 ms) to tame sudden impacts, gentle release (280 ms) for natural cadence
    hop_sec = hop / float(sample_rate)
    att_coeff = math.exp(-hop_sec / 0.015)
    rel_coeff = math.exp(-hop_sec / 0.280)

    smooth_gain = np.empty_like(desired_gain)
    g = float(desired_gain[0])
    for i in range(n_frames):
        dg = float(desired_gain[i])
        coeff = att_coeff if dg < g else rel_coeff
        g = coeff * g + (1.0 - coeff) * dg
        smooth_gain[i] = g

    # Interpolate frame gains to per-sample envelope
    frame_centers = np.arange(n_frames, dtype=np.float64) * hop + 0.5 * frame_len
    sample_idx = np.arange(len(samples), dtype=np.float64)
    sample_gain = np.interp(sample_idx, frame_centers, smooth_gain)

    active_mask = activity > 0.5
    if np.any(active_mask):
        median_gain_db = dbfs(float(np.median(smooth_gain[active_mask])))
    else:
        median_gain_db = dbfs(float(np.median(smooth_gain)))

    return samples * sample_gain, dbfs(noise_rms), median_gain_db


def apply_soft_limiter(samples: np.ndarray, ceiling_dbfs: float = -1.0, knee_dbfs: float = -3.5) -> np.ndarray:
    """Smooth rational soft-knee limiter that guarantees zero hard clipping."""
    ceiling = 10.0 ** (ceiling_dbfs / 20.0)
    knee = min(10.0 ** (knee_dbfs / 20.0), ceiling * 0.85)
    headroom = ceiling - knee

    ax = np.abs(samples)
    over = ax > knee
    out = samples.copy()
    if np.any(over):
        excess = ax[over] - knee
        mag = knee + headroom * (excess / (headroom + excess))
        out[over] = np.sign(samples[over]) * mag
    return np.clip(out, -ceiling, ceiling)


def process_audio(
    samples: np.ndarray,
    sample_rate: int,
    hpf_hz: float = 150.0,
    denoise_strength: float = 0.45,
    target_dbfs: float = -18.0,
    max_gain_db: float = 30.0,
    ceiling_dbfs: float = -1.0,
) -> tuple[np.ndarray, float, float, float]:
    if len(samples) == 0:
        return samples.copy(), 0.0, -120.0, 0.0

    # Remove residual DC offset first
    x = samples - float(np.mean(samples))
    low_before = band_energy_db(x, sample_rate, max(hpf_hz * 0.8, 100.0))

    x = apply_highpass(x, sample_rate, hpf_hz)
    low_after = band_energy_db(x, sample_rate, max(hpf_hz * 0.8, 100.0))

    if denoise_strength > 0.0:
        x = apply_gentle_denoise(x, sample_rate, denoise_strength)

    x, noise_db, median_gain_db = apply_noise_aware_leveler(
        x,
        sample_rate,
        target_dbfs=target_dbfs,
        max_gain_db=max_gain_db,
    )
    x = apply_soft_limiter(x, ceiling_dbfs=ceiling_dbfs)
    return x, max(0.0, low_before - low_after), noise_db, median_gain_db


def process_file(
    in_path: Path,
    out_path: Path,
    hpf_hz: float = 150.0,
    denoise_strength: float = 0.45,
    target_dbfs: float = -18.0,
    max_gain_db: float = 30.0,
    ceiling_dbfs: float = -1.0,
) -> ProcessMetrics:
    raw, sr, in_bits = read_wav_float(in_path)
    duration = len(raw) / float(sr) if sr > 0 else 0.0
    in_peak = dbfs(float(np.max(np.abs(raw)))) if len(raw) else -120.0
    in_rms = dbfs(math.sqrt(float(np.mean(raw * raw)))) if len(raw) else -120.0
    in_clipped = count_clipped_samples(raw, in_bits)

    out, low_atten, noise_db, median_gain_db = process_audio(
        raw,
        sr,
        hpf_hz=hpf_hz,
        denoise_strength=denoise_strength,
        target_dbfs=target_dbfs,
        max_gain_db=max_gain_db,
        ceiling_dbfs=ceiling_dbfs,
    )
    write_wav_pcm16(out_path, out, sr)

    out_peak = dbfs(float(np.max(np.abs(out)))) if len(out) else -120.0
    out_rms = dbfs(math.sqrt(float(np.mean(out * out)))) if len(out) else -120.0
    out_clipped = count_clipped_samples(out, 16)

    return ProcessMetrics(
        input_path=str(in_path),
        output_path=str(out_path),
        sample_rate=sr,
        input_bits=in_bits,
        output_bits=16,
        duration_sec=round(duration, 3),
        in_peak_dbfs=round(in_peak, 2),
        in_rms_dbfs=round(in_rms, 2),
        in_clipped_samples=in_clipped,
        out_peak_dbfs=round(out_peak, 2),
        out_rms_dbfs=round(out_rms, 2),
        out_clipped_samples=out_clipped,
        low_band_attenuation_db=round(low_atten, 2),
        estimated_noise_dbfs=round(noise_db, 2),
        median_speech_gain_db=round(median_gain_db, 2),
    )


def default_output_for_file(in_path: Path) -> Path:
    return in_path.with_name(f"{in_path.stem}_clean.wav")


def run_batch(
    src_dir: Path,
    dst_dir: Path,
    overwrite: bool,
    args: argparse.Namespace,
) -> list[ProcessMetrics]:
    dst_dir.mkdir(parents=True, exist_ok=True)
    results: list[ProcessMetrics] = []
    for wav_path in sorted(src_dir.glob("*.wav")):
        if wav_path.name.endswith("_clean.wav"):
            continue
        out_path = dst_dir / wav_path.name
        if out_path.exists() and not overwrite and out_path.stat().st_mtime >= wav_path.stat().st_mtime:
            continue
        metrics = process_file(
            wav_path,
            out_path,
            hpf_hz=args.hpf,
            denoise_strength=args.denoise,
            target_dbfs=args.target_dbfs,
            max_gain_db=args.max_gain_db,
            ceiling_dbfs=args.ceiling_dbfs,
        )
        results.append(metrics)
        if not args.json:
            print(
                f"[OK] {wav_path.name} ({metrics.input_bits}-bit {metrics.sample_rate}Hz, "
                f"{metrics.duration_sec:.1f}s): "
                f"RMS {metrics.in_rms_dbfs:.1f}->{metrics.out_rms_dbfs:.1f} dBFS, "
                f"Peak {metrics.in_peak_dbfs:.1f}->{metrics.out_peak_dbfs:.1f} dBFS, "
                f"Clipped {metrics.in_clipped_samples}->{metrics.out_clipped_samples}",
                flush=True,
            )
    return results


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="Input WAV file or directory containing EchoSync WAV files")
    parser.add_argument("-o", "--output", type=Path, help="Output WAV file or directory")
    parser.add_argument("--hpf", type=float, default=150.0, help="High-pass cutoff Hz (0 to disable, default 150)")
    parser.add_argument("--denoise", type=float, default=0.45, help="Gentle spectral denoise strength 0..1 (default 0.45)")
    parser.add_argument("--target-dbfs", type=float, default=-18.0, help="Target speech RMS dBFS (default -18)")
    parser.add_argument("--max-gain-db", type=float, default=30.0, help="Maximum speech boost in dB (default 30)")
    parser.add_argument("--ceiling-dbfs", type=float, default=-1.0, help="Soft limiter ceiling dBFS (default -1.0)")
    parser.add_argument("--overwrite", action="store_true", help="Re-process files even if output is newer")
    parser.add_argument("--watch", action="store_true", help="Poll directory continuously for new WAV files")
    parser.add_argument("--interval", type=float, default=5.0, help="Watch polling interval in seconds (default 5)")
    parser.add_argument("--json", action="store_true", help="Emit JSON metrics summary to stdout")
    args = parser.parse_args(argv)

    src: Path = args.input
    if not src.exists():
        print(f"Input path does not exist: {src}", file=sys.stderr)
        return 2

    if src.is_file():
        out_path = args.output if args.output else default_output_for_file(src)
        if out_path.is_dir():
            out_path = out_path / src.name
        m = process_file(
            src,
            out_path,
            hpf_hz=args.hpf,
            denoise_strength=args.denoise,
            target_dbfs=args.target_dbfs,
            max_gain_db=args.max_gain_db,
            ceiling_dbfs=args.ceiling_dbfs,
        )
        if args.json:
            print(json.dumps(asdict(m), ensure_ascii=False, indent=2))
        else:
            print(
                f"[OK] {src.name} -> {out_path} ({m.input_bits}-bit {m.sample_rate}Hz, {m.duration_sec:.1f}s)\n"
                f"     In : peak={m.in_peak_dbfs:.2f} dBFS, rms={m.in_rms_dbfs:.2f} dBFS, clipped={m.in_clipped_samples}\n"
                f"     Out: peak={m.out_peak_dbfs:.2f} dBFS, rms={m.out_rms_dbfs:.2f} dBFS, clipped={m.out_clipped_samples}\n"
                f"     DSP: low-band cut={m.low_band_attenuation_db:.1f} dB, noise={m.estimated_noise_dbfs:.1f} dBFS, "
                f"median speech gain={m.median_speech_gain_db:+.1f} dB"
            )
        return 0

    dst_dir = args.output if args.output else (src / "processed")
    if args.watch:
        print(f"Watching {src} -> {dst_dir} every {args.interval:.1f}s ...", flush=True)
        try:
            while True:
                run_batch(src, dst_dir, args.overwrite, args)
                time.sleep(max(args.interval, 0.5))
        except KeyboardInterrupt:
            return 0
    else:
        results = run_batch(src, dst_dir, args.overwrite, args)
        if args.json:
            print(json.dumps([asdict(r) for r in results], ensure_ascii=False, indent=2))
        else:
            print(f"Processed {len(results)} file(s) -> {dst_dir}")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())

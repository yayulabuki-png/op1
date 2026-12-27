#!/usr/bin/env python3
"""Offline Meta Piano acoustic-parameter measurement generator.

Reads source recordings only during offline analysis. Input is preserved
at float64 precision, with native sample rates from 22.05 to 192 kHz and mono/
stereo channel-aware analysis. Stable spectral peaks and phase trajectories
receive bounded time-domain DFT refinement. The output contains scalar model
parameters: per-partial amplitude/frequency/phase trajectories, envelope
measurements, residual-noise bands, stereo balances, decay estimates and
soundboard-mode excitation. It never emits PCM audio, waveform tables,
multisamples or playback assets.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
import os
import re
import statistics
import sys
import tempfile
import urllib.request
import zipfile
from collections import Counter
from pathlib import Path
from typing import Optional
from types import SimpleNamespace

import numpy as np
import soundfile as sf

# The generator is also launched as a script by CMake. Add the repository or
# packaged root so the shared measurement-engine constants resolve in both
# script and module execution modes.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from measurement_engine import (
    MIN_PARTIAL_FREQUENCY_RATIO,
    MAX_PARTIAL_FREQUENCY_RATIO,
    LOSSLESS_AUDIO_SUBTYPES,
)

RELEASE_REPO = "facebookincubator/Meta-open-sound"
RELEASE_TAG = "meta-piano-v1.0.1"
ASSET_NAME = "meta-open-sound-meta-piano-wav.zip"
EXPECTED_KEYS = range(21, 109)
LAYERS = range(1, 5)
PARTIAL_COUNT = 128
NOISE_EDGES = (25.0, 60.0, 120.0, 240.0, 480.0, 960.0, 1920.0, 3840.0, 7680.0, 14000.0, 22000.0)
ENVELOPE_TIMES = (
    0.000, 0.005, 0.010, 0.015, 0.020, 0.030, 0.040, 0.055, 0.075,
    0.100, 0.140, 0.200, 0.280, 0.400, 0.560, 0.800, 1.200, 1.800,
    2.600, 3.800, 5.500, 8.000, 10.0, 12.0, 14.0, 16.0, 18.0,
)
PARTIAL_TIMES = (
    0.025, 0.045, 0.070, 0.100, 0.140, 0.200, 0.280, 0.380,
    0.520, 0.700, 0.920, 1.200, 1.550, 2.000, 2.600, 3.300,
    4.200, 5.300, 6.700, 8.400, 10.500, 13.000,
)
BODY_MEASURE_INDEX = 10
BODY_MEASURE_TIME = PARTIAL_TIMES[BODY_MEASURE_INDEX]
TRACK_WINDOW_SECONDS = 0.180
MIN_PARTIAL_WINDOW_SECONDS = 0.050
FFT_SIZE = 16384
BODY_MODE_COUNT = 24
BODY_FALLBACK = tuple(float(v) for v in np.linspace(45.0, 2200.0, BODY_MODE_COUNT))
NOTE_SEMITONES = {
    "C": 0, "Cs": 1, "D": 2, "Ds": 3, "E": 4, "F": 5,
    "Fs": 6, "G": 7, "Gs": 8, "A": 9, "As": 10, "B": 11,
}
NAME_RE = re.compile(
    r"INSPiano_Vel(?P<vel>[0-9]{2})_(?P<note>Cs|Ds|Fs|Gs|As|[A-G])(?P<oct>-?[0-9]+)_01\.wav$",
    re.IGNORECASE,
)


def parse_filename(name: str):
    match = NAME_RE.search(Path(name).name)
    if not match:
        raise ValueError(f"unrecognized sample name: {name}")
    token = match.group("note")
    token = token[0].upper() + token[1:].lower()
    midi = (int(match.group("oct")) + 1) * 12 + NOTE_SEMITONES[token]
    layer = int(match.group("vel"))
    if midi not in EXPECTED_KEYS or layer not in LAYERS:
        raise ValueError(f"key/layer outside Meta Piano map: {name}")
    return midi, layer


def partial_analysis_windows(fundamental_hz: float):
    """Choose short amplitude and longer frequency windows per piano register."""
    fundamental = max(float(fundamental_hz), 1.0)
    partial_window = float(np.clip(
        5.0 / fundamental, MIN_PARTIAL_WINDOW_SECONDS, TRACK_WINDOW_SECONDS))
    frequency_window = float(np.clip(
        12.0 / fundamental, partial_window, 0.55))
    return partial_window, frequency_window


def expected_frequency(midi: int) -> float:
    return 440.0 * 2.0 ** ((midi - 69) / 12.0)


def db(value: float, floor: float = 1e-15) -> float:
    return 20.0 * math.log10(max(float(value), floor))


def frame_rms(
    signal: np.ndarray,
    sr: int,
    frame_ms: float = 2.5,
    max_frames_per_chunk: int = 4096,
):
    """Compute frame RMS with a bounded working set, including zero-padded tail."""
    if max_frames_per_chunk <= 0:
        raise ValueError("max_frames_per_chunk must be positive")
    frame = max(1, int(round(sr * frame_ms / 1000.0)))
    count = int(math.ceil(len(signal) / frame))
    envelope = np.empty(count, dtype=np.float64)
    for first_frame in range(0, count, max_frames_per_chunk):
        frame_count = min(max_frames_per_chunk, count - first_frame)
        sample_start = first_frame * frame
        sample_stop = min(len(signal), (first_frame + frame_count) * frame)
        chunk = np.asarray(signal[sample_start:sample_stop], dtype=np.float64)
        required = frame_count * frame
        if len(chunk) < required:
            padded = np.zeros(required, dtype=np.float64)
            padded[:len(chunk)] = chunk
            chunk = padded
        blocks = chunk.reshape(frame_count, frame)
        envelope[first_frame:first_frame + frame_count] = np.sqrt(
            np.mean(blocks * blocks, axis=1) + 1e-30
        )
    return envelope, frame / sr


def sample_curve(env: np.ndarray, step: float, onset_s: float, times):
    positions = (onset_s + np.asarray(times, dtype=np.float64)) / step - 0.5
    x = np.arange(len(env), dtype=np.float64)
    values = np.interp(positions, x, env, left=0.0, right=0.0)
    return np.maximum(values, 0.0)


def onset_from_envelope(env: np.ndarray, step: float):
    peak = float(np.max(env))
    if peak <= 1e-12:
        return 0.0
    active = np.flatnonzero(env >= max(peak * 10.0 ** (-55.0 / 20.0), 1e-8))
    return float(active[0] * step) if len(active) else 0.0


def fft_profile(x: np.ndarray, sr: int, centre_s: float, duration_s: float = TRACK_WINDOW_SECONDS):
    half = 0.5 * duration_s
    start_s = max(0.0, centre_s - half)
    stop_s = min(len(x) / float(sr), centre_s + half)
    if stop_s - start_s < 0.030:
        return None
    start = int(start_s * sr)
    stop = min(len(x), int(stop_s * sr))
    segment = np.array(x[start:stop], dtype=np.float64, copy=True)
    if len(segment) < int(0.030 * sr):
        return None
    segment -= float(np.mean(segment))
    window = np.hanning(len(segment))
    window_sum = float(np.sum(window))
    segment *= window
    nfft = max(FFT_SIZE, 1 << int(math.ceil(math.log2(len(segment)))))
    complex_spectrum = np.fft.rfft(segment, n=nfft)
    spectrum = np.abs(complex_spectrum)
    freqs = np.fft.rfftfreq(nfft, 1.0 / sr)
    amplitude = (2.0 * spectrum / max(window_sum, 1e-15)).astype(np.float64)
    phase = np.angle(complex_spectrum)
    return freqs, amplitude, spectrum, window_sum, phase, start_s


def peak_in_band(freqs: np.ndarray, amplitude: np.ndarray, centre: float, tolerance: float):
    lo = max(1, int(np.searchsorted(freqs, max(0.0, centre - tolerance), side="left")))
    hi = min(len(amplitude) - 1, int(np.searchsorted(freqs, centre + tolerance, side="right")))
    if hi <= lo:
        return None
    idx = lo + int(np.argmax(amplitude[lo:hi]))
    y0, y1, y2 = [math.log(max(float(amplitude[j]), 1e-30)) for j in (idx - 1, idx, idx + 1)]
    den = y0 - 2.0 * y1 + y2
    offset = 0.0 if abs(den) < 1e-15 else 0.5 * (y0 - y2) / den
    offset = float(np.clip(offset, -0.5, 0.5))
    resolution = float(freqs[1] - freqs[0])
    return (idx + offset) * resolution, float(amplitude[idx]), idx


def refine_frequency_peak(signal: np.ndarray, sr: int, start_s: float,
                           stop_s: float, initial_hz: float,
                           search_hz: Optional[float] = None,
                           iterations: int = 5) -> float:
    """Refine a local spectral peak with a bounded, windowed time-domain DFT.

    The FFT/parabolic result chooses the local maximum; a safeguarded Newton
    search then optimizes its squared Fourier magnitude with analytic first and
    second derivatives. The bounded search prevents adjacent harmonics or
    nearby unison peaks from stealing the estimate.
    """
    if (not math.isfinite(initial_hz) or initial_hz <= 0.0 or
            not math.isfinite(start_s) or not math.isfinite(stop_s) or
            stop_s <= start_s):
        return float(initial_hz)

    start = max(0, int(start_s * sr))
    stop = min(len(signal), int(stop_s * sr))
    if stop - start < max(32, int(0.030 * sr)):
        return float(initial_hz)

    segment = np.asarray(signal[start:stop], dtype=np.float64).copy()
    segment -= float(np.mean(segment))
    window = np.hanning(len(segment))
    weighted = segment * window
    sample_time = (np.arange(len(segment), dtype=np.float64) -
                   0.5 * (len(segment) - 1)) / float(sr)
    duration = len(segment) / float(sr)
    span = (max(2.0 / duration, 0.5) if search_hz is None
            else max(float(search_hz), 1e-6))
    lower = max(1e-6, float(initial_hz) - span)
    upper = float(initial_hz) + span
    frequency = float(np.clip(initial_hz, lower, upper))
    maximum_step = 0.5 / duration
    two_pi = 2.0 * math.pi

    for _ in range(max(1, min(int(iterations), 8))):
        phase = np.exp((-1j * two_pi * frequency) * sample_time)
        spectrum = np.sum(weighted * phase)
        first = np.sum(weighted * phase * (-1j * two_pi * sample_time))
        second = np.sum(weighted * phase *
                        (-(two_pi * two_pi) * sample_time * sample_time))
        gradient = 2.0 * float(np.real(np.conj(spectrum) * first))
        curvature = 2.0 * float(np.real(
            np.conj(spectrum) * second + np.conj(first) * first))
        if (not math.isfinite(gradient) or not math.isfinite(curvature) or
                curvature >= -1e-24):
            break

        step = float(np.clip(gradient / curvature,
                             -maximum_step, maximum_step))
        candidate = float(np.clip(frequency - step, lower, upper))
        current_power = float(abs(spectrum) ** 2)
        accepted = False
        for _line_search in range(6):
            candidate_phase = np.exp((-1j * two_pi * candidate) * sample_time)
            candidate_power = float(abs(np.sum(weighted * candidate_phase)) ** 2)
            tolerance = max(current_power * 1e-14, 1e-30)
            if candidate_power + tolerance >= current_power:
                accepted = True
                break
            candidate = 0.5 * (candidate + frequency)
        if not accepted:
            break
        if abs(candidate - frequency) < 1e-10:
            frequency = candidate
            break
        frequency = candidate

    return frequency


def phase_at_frequency(signal: np.ndarray, sr: int, start_s: float,
                        stop_s: float, frequency_hz: float,
                        reference_time_s: float) -> float:
    """Estimate sine-phase at a reference time using a direct complex DFT."""
    start = max(0, int(start_s * sr))
    stop = min(len(signal), int(stop_s * sr))
    if (stop - start < max(32, int(0.030 * sr)) or
            not math.isfinite(frequency_hz) or frequency_hz <= 0.0):
        return 0.0
    segment = np.asarray(signal[start:stop], dtype=np.float64).copy()
    segment -= float(np.mean(segment))
    window = np.hanning(len(segment))
    sample_index = np.arange(len(segment), dtype=np.float64)
    phasor = np.sum(
        segment * window *
        np.exp((-1j * 2.0 * math.pi * frequency_hz / sr) * sample_index)
    )
    # The positive-frequency DFT coefficient of a sine is shifted by -pi/2.
    actual_start_s = start / float(sr)
    phase = (float(np.angle(phasor)) + 0.5 * math.pi -
             2.0 * math.pi * frequency_hz *
             (actual_start_s - reference_time_s))
    return float(math.atan2(math.sin(phase), math.cos(phase)))


def phase_at_spectrum_bin(fft_phase: float, frequency_hz: float,
                           window_start_s: float, sr: int,
                           reference_time_s: float) -> float:
    """Move an FFT-bin sine phase from its sample-aligned window to a reference time.

    fft_profile slices at int(window_start_s * sr), so the FFT phase origin is
    that integer sample, not the unrounded requested window start.
    """
    actual_start_s = int(window_start_s * sr) / float(sr)
    phase = (float(fft_phase) + 0.5 * math.pi -
             2.0 * math.pi * frequency_hz *
             (actual_start_s - reference_time_s))
    return float(math.atan2(math.sin(phase), math.cos(phase)))


def two_peak_spread(freqs, amplitude, centre, tolerance):
    """Return signed unison split (cents) and secondary/primary amplitude ratio."""
    peak = peak_in_band(freqs, amplitude, centre, tolerance)
    if peak is None:
        return 0.0, 0.0, None
    frequency, strength, index = peak
    lo = max(2, int(np.searchsorted(freqs, centre - tolerance, side="left")))
    hi = min(len(amplitude) - 2, int(np.searchsorted(freqs, centre + tolerance, side="right")))
    candidates = []
    for idx in range(lo + 1, hi):
        if abs(idx - index) < 2 or amplitude[idx] < strength * 0.08:
            continue
        if amplitude[idx] >= amplitude[idx - 1] and amplitude[idx] > amplitude[idx + 1]:
            candidates.append(idx)
    if not candidates:
        return 0.0, 0.0, None
    second = max(candidates, key=lambda idx: float(amplitude[idx]))
    ratio = float(amplitude[second] / max(strength, 1e-15))
    if ratio < 0.12:
        return 0.0, 0.0, None
    split = 1200.0 * math.log2(
        max(float(freqs[second]), 1e-6) / max(frequency, 1e-6))
    return float(np.clip(split, -12.0, 12.0)), float(np.clip(ratio, 0.0, 0.9)), int(second)


def partial_decay_fit_t20(times, relative_amplitude, note_envelope, fallback):
    """Estimate a partial's natural decay T20 from its measured absolute trajectory."""
    times = np.asarray(times, dtype=np.float64)
    amplitude = np.maximum(np.asarray(relative_amplitude, dtype=np.float64), 0.0)
    envelope = np.maximum(np.asarray(note_envelope, dtype=np.float64), 0.0)
    absolute = amplitude * envelope
    peak = float(np.max(absolute)) if len(absolute) else 0.0
    mask = ((times >= 0.20) & (times <= 10.5) &
            (absolute >= max(peak * 0.015, 1e-7)))
    if np.count_nonzero(mask) < 4:
        return float(fallback), int(np.count_nonzero(mask)), False
    levels = 20.0 * np.log10(np.maximum(absolute[mask], 1e-12))
    slope = float(np.polyfit(times[mask], levels, 1)[0])
    if not math.isfinite(slope) or slope >= -0.05:
        return float(fallback), int(np.count_nonzero(mask)), False
    value = float(np.clip(-20.0 / slope, 0.15, 18.0))
    return value, int(np.count_nonzero(mask)), True


def decay_fit_t20(env: np.ndarray, step: float, peak_idx: int):
    times = (np.arange(len(env)) + 0.5) * step
    levels = 20.0 * np.log10(np.maximum(env, 1e-12))
    peak_level = float(levels[peak_idx])
    mask = ((times >= peak_idx * step + 0.20) &
            (times <= min(times[-1], peak_idx * step + 3.0)) &
            (levels >= peak_level - 55.0))
    if int(np.count_nonzero(mask)) < 12:
        return 3.0
    slope = float(np.polyfit(times[mask], levels[mask], 1)[0])
    if not math.isfinite(slope) or slope >= -0.05:
        return 3.0
    return float(np.clip(-20.0 / slope, 0.15, 18.0))



def sha256_audio_source(payload: bytes | str | os.PathLike, chunk_bytes: int = 1024 * 1024) -> str:
    """Hash a memory payload or stream a path without duplicating a large audio file."""
    digest = hashlib.sha256()
    if isinstance(payload, (str, os.PathLike)):
        with Path(payload).open("rb") as stream:
            for chunk in iter(lambda: stream.read(chunk_bytes), b""):
                digest.update(chunk)
    else:
        digest.update(payload)
    return digest.hexdigest()


def analyze_zip_member(
    archive: zipfile.ZipFile,
    name: str,
    temp_root: Path,
    expected_sha256: Optional[str] = None,
) -> dict:
    """Spool one ZIP member while hashing it, then analyse its temporary path.

    The same streamed digest verifies the release manifest and populates the
    measurement record. The analyser is told not to reread the temporary WAV
    solely to compute a second copy of its SHA-256.
    """
    temp_root.mkdir(parents=True, exist_ok=True)
    suffix = Path(name).suffix or ".wav"
    descriptor, temporary_name = tempfile.mkstemp(
        prefix="meta-piano-member-", suffix=suffix, dir=temp_root
    )
    temporary_path = Path(temporary_name)
    digest = hashlib.sha256()
    try:
        copied = 0
        with os.fdopen(descriptor, "wb") as destination:
            with archive.open(name, "r") as source:
                while True:
                    chunk = source.read(1024 * 1024)
                    if not chunk:
                        break
                    destination.write(chunk)
                    digest.update(chunk)
                    copied += len(chunk)
        expected_size = archive.getinfo(name).file_size
        if copied != expected_size:
            raise ValueError(
                f"{name}: ZIP member size mismatch (expected {expected_size}, copied {copied})"
            )
        source_sha256 = digest.hexdigest()
        if expected_sha256 and source_sha256.lower() != expected_sha256.lower():
            raise ValueError(f"source SHA-256 mismatch: {Path(name).name}")
        measurement = analyze_wav(
            name, temporary_path, include_source_hash=False
        )
        measurement["sha256"] = source_sha256
        return measurement
    finally:
        temporary_path.unlink(missing_ok=True)


def _audio_source(payload: bytes | str | os.PathLike):
    return os.fspath(payload) if isinstance(payload, (str, os.PathLike)) else io.BytesIO(payload)


def _read_audio_to_memmap(
    payload: bytes | str | os.PathLike,
    info,
    temp_root: Path,
    chunk_frames: int = 262144,
) -> np.memmap:
    """Decode a supported source incrementally into a temporary float64 memmap."""
    if chunk_frames <= 0:
        raise ValueError("chunk_frames must be positive")
    frames = int(info.frames)
    channels = int(info.channels)
    if frames <= 0:
        raise ValueError("audio source contains no frames")
    if channels < 1 or channels > 2:
        raise ValueError(f"only mono or stereo audio is supported, got {channels} channels")

    temp_root.mkdir(parents=True, exist_ok=True)
    path = temp_root / "source-audio-float64.bin"
    audio = None
    try:
        audio = np.memmap(path, dtype=np.float64, mode="w+", shape=(frames, channels))
        with sf.SoundFile(_audio_source(payload), mode="r") as reader:
            if (
                int(reader.frames) != frames
                or int(reader.channels) != channels
                or int(reader.samplerate) != int(info.samplerate)
            ):
                raise ValueError("audio source metadata changed between inspection and decode")
            offset = 0
            while offset < frames:
                request = min(chunk_frames, frames - offset)
                chunk = reader.read(
                    frames=request, dtype="float64", always_2d=True
                )
                if len(chunk) != request:
                    raise ValueError(
                        f"audio source ended early: expected {frames} frames, read {offset + len(chunk)}"
                    )
                if not np.isfinite(chunk).all():
                    raise ValueError("audio source contains non-finite sample values")
                audio[offset:offset + request] = chunk
                offset += request
        audio.flush()
        return audio
    except BaseException:
        if audio is not None:
            try:
                audio._mmap.close()
            except Exception:
                pass
        try:
            path.unlink()
        except OSError:
            pass
        raise


def _summarize_audio(audio: np.ndarray, channels: int, chunk_frames: int = 262144):
    """Calculate source/channel statistics without materializing full-length mixes."""
    if chunk_frames <= 0:
        raise ValueError("chunk_frames must be positive")
    if audio.ndim != 2 or audio.shape[1] != channels or channels not in (1, 2):
        raise ValueError("audio buffer shape does not match its channel metadata")

    names = ("mono",) if channels == 1 else ("mid", "left", "right", "side")
    sums = {name: 0.0 for name in names}
    sumsquares = {name: 0.0 for name in names}
    peaks = {name: 0.0 for name in names}
    cross_sum = 0.0
    left_sum = right_sum = left_squares = right_squares = 0.0
    clipped_samples = 0
    audio_peak = 0.0
    frames = int(audio.shape[0])
    clipping_threshold = 1.0 - 2.0 ** -20

    for start in range(0, frames, chunk_frames):
        stop = min(frames, start + chunk_frames)
        block = np.asarray(audio[start:stop], dtype=np.float64)
        left = block[:, 0]
        if channels == 1:
            candidates = {"mono": left}
            right = left
        else:
            right = block[:, 1]
            candidates = {
                "mid": 0.5 * (left + right),
                "left": left,
                "right": right,
                "side": 0.5 * (left - right),
            }
        for name, values in candidates.items():
            sums[name] += float(np.sum(values, dtype=np.float64))
            sumsquares[name] += float(np.dot(values, values))
            peaks[name] = max(peaks[name], float(np.max(np.abs(values))))
        left_sum += float(np.sum(left, dtype=np.float64))
        right_sum += float(np.sum(right, dtype=np.float64))
        left_squares += float(np.dot(left, left))
        right_squares += float(np.dot(right, right))
        cross_sum += float(np.dot(left, right))
        clipped_samples += int(np.count_nonzero(np.abs(block) >= clipping_threshold))
        audio_peak = max(audio_peak, float(np.max(np.abs(block))))

    means = {name: value / frames for name, value in sums.items()}
    rms = {
        name: math.sqrt(max(sumsquares[name] / frames, 0.0) + 1e-30)
        for name in names
    }
    if channels == 1:
        mid_rms = rms["mono"]
        side_rms = 0.0
        stereo_correlation = 1.0 if rms["mono"] > 1e-12 else 0.0
        channel_rms = {"mono": rms["mono"]}
        channel_mean = {"mono": means["mono"]}
        channel_peak = {"mono": peaks["mono"]}
    else:
        mid_rms = rms["mid"]
        side_rms = rms["side"]
        left_mean = left_sum / frames
        right_mean = right_sum / frames
        left_variance = max(left_squares / frames - left_mean * left_mean, 0.0)
        right_variance = max(right_squares / frames - right_mean * right_mean, 0.0)
        covariance = cross_sum / frames - left_mean * right_mean
        left_std = math.sqrt(left_variance)
        right_std = math.sqrt(right_variance)
        stereo_correlation = (
            float(np.clip(covariance / (left_std * right_std), -1.0, 1.0))
            if left_std > 1e-12 and right_std > 1e-12 else 0.0
        )
        channel_rms = {name: rms[name] for name in ("mid", "left", "right", "side")}
        channel_mean = means
        channel_peak = peaks

    return {
        "channel_rms": channel_rms,
        "channel_mean": channel_mean,
        "channel_peak": channel_peak,
        "mid_rms": mid_rms,
        "side_rms": side_rms,
        "stereo_correlation": stereo_correlation,
        "clipping_fraction": clipped_samples / max(frames * channels, 1),
        "audio_peak": audio_peak,
    }


def _analysis_channel_view(audio: np.ndarray, channel: str, temp_root: Path):
    if audio.shape[1] == 1:
        return audio[:, 0]
    if channel == "left":
        return audio[:, 0]
    if channel == "right":
        return audio[:, 1]
    if channel not in ("mid", "side"):
        raise ValueError(f"unsupported analysis channel: {channel}")
    path = temp_root / f"analysis-channel-{channel}-float64.bin"
    view = np.memmap(path, dtype=np.float64, mode="w+", shape=(audio.shape[0],))
    for start in range(0, audio.shape[0], 262144):
        stop = min(audio.shape[0], start + 262144)
        left = audio[start:stop, 0]
        right = audio[start:stop, 1]
        view[start:stop] = (
            0.5 * (left + right) if channel == "mid"
            else 0.5 * (left - right)
        )
    view.flush()
    return view


def _analyze_ncw(
    name: str,
    payload: Path,
    midi: int,
    layer: int,
    strict_format: bool,
    include_source_hash: bool,
):
    """Decode the verified NCW subset to a float64 memmap and reuse audio analysis."""
    from tools.ncw_stream import decode_ncw_to_memmap

    with tempfile.TemporaryDirectory(prefix="pure-piano-ncw-") as temporary_directory:
        temp_root = Path(temporary_directory)
        decoded_path = temp_root / "decoded-float64.bin"
        audio, ncw_info = decode_ncw_to_memmap(payload, decoded_path)
        subtype = (
            "FLOAT" if ncw_info.sample_format == "float32"
            else f"PCM_{ncw_info.bits_per_sample}"
        )
        info = SimpleNamespace(
            samplerate=ncw_info.sample_rate,
            channels=ncw_info.channels,
            subtype=subtype,
        )
        try:
            if info.subtype not in LOSSLESS_AUDIO_SUBTYPES:
                raise ValueError(f"{name}: NCW decoder returned unsupported sample format {subtype}")
            if strict_format and (
                info.samplerate != 48000 or info.subtype != "PCM_24" or info.channels != 2
            ):
                raise ValueError(
                    f"{name}: expected 48kHz PCM_24 stereo, got "
                    f"{info.samplerate}Hz {info.subtype} {info.channels}ch"
                )
            if info.samplerate < 22050 or info.samplerate > 192000:
                raise ValueError(
                    f"{name}: supported analysis sample rates are 22050–192000 Hz, "
                    f"got {info.samplerate} Hz"
                )
            return _analyze_wav_audio(
                name, payload, info, audio, midi, layer,
                include_source_hash, temp_root
            )
        finally:
            # Decoder maps are caller-owned and must close before temporary
            # directory cleanup on Windows.
            audio.flush()
            audio._mmap.close()


def analyze_wav(name: str, payload: bytes | Path, strict_format: bool = True, include_source_hash: bool = True):
    """Measure one isolated note using bounded-memory, file-backed audio input.

    SoundFile paths are decoded in chunks into a temporary float64 memory map.
    Standalone .ncw paths use the conservative block decoder to create the same
    file-backed representation. FFT and time-domain analysis read only the
    windows they need; source audio is never embedded in the resulting preset.
    """
    midi, layer = parse_filename(name)
    if isinstance(payload, (str, os.PathLike)) and Path(payload).suffix.lower() == ".ncw":
        return _analyze_ncw(
            name, Path(payload), midi, layer, strict_format, include_source_hash
        )
    info = sf.info(_audio_source(payload))
    if info.subtype not in LOSSLESS_AUDIO_SUBTYPES:
        raise ValueError(
            f"{name}: precision analysis requires linear PCM or IEEE float; "
            f"got {info.subtype}"
        )
    if strict_format and (
        info.samplerate != 48000 or info.subtype != "PCM_24" or info.channels != 2
    ):
        raise ValueError(
            f"{name}: expected 48kHz PCM_24 stereo, got "
            f"{info.samplerate}Hz {info.subtype} {info.channels}ch"
        )
    if info.samplerate < 22050 or info.samplerate > 192000:
        raise ValueError(
            f"{name}: supported analysis sample rates are 22050–192000 Hz, "
            f"got {info.samplerate} Hz"
        )
    if info.channels < 1 or info.channels > 2:
        raise ValueError(
            f"{name}: only mono or stereo audio is supported, got {info.channels} channels"
        )
    with tempfile.TemporaryDirectory(prefix="pure-piano-measure-") as temp:
        temp_root = Path(temp)
        audio = _read_audio_to_memmap(payload, info, temp_root)
        try:
            return _analyze_wav_audio(
                name, payload, info, audio, midi, layer, include_source_hash, temp_root
            )
        finally:
            # Windows will not remove an open mapped file when the temporary
            # directory exits. Close the mapping before TemporaryDirectory cleanup.
            audio.flush()
            audio._mmap.close()


def _analyze_wav_audio(
    name: str, payload: bytes | Path, info, audio: np.ndarray,
    midi: int, layer: int, include_source_hash: bool, temp_root: Path,
):
    sr = int(info.samplerate)
    left = audio[:, 0]
    right = audio[:, 1] if info.channels >= 2 else left
    summary = _summarize_audio(audio, int(info.channels))
    channel_rms = summary["channel_rms"]
    analysis_channel = max(channel_rms, key=channel_rms.get)
    # Mid-only analysis can erase a perfectly valid anti-phase stereo sample.
    # Use the strongest representation for pitch/envelope analysis while
    # keeping both original channels file-backed for stereo measurements.
    sample_rms = channel_rms[analysis_channel]
    if sample_rms <= 1e-7:
        raise ValueError(f"{name}: silent or near-silent source")
    mono = _analysis_channel_view(audio, analysis_channel, temp_root)

    env, env_step = frame_rms(mono, sr)
    onset_s = onset_from_envelope(env, env_step)
    peak_idx = int(np.argmax(env))
    peak_env = float(env[peak_idx])
    envelope = np.clip(sample_curve(env, env_step, onset_s, ENVELOPE_TIMES) / sample_rms, 0.0, 8.0)
    peak_time = peak_idx * env_step
    attack_end = min(len(env), int((onset_s + 0.25) / env_step))
    peak_attack = float(np.max(env[int(onset_s / env_step):max(int(onset_s / env_step) + 1, attack_end)]))
    onset_index = min(len(env) - 1, int(onset_s / env_step))
    threshold10 = peak_attack * 0.10
    threshold90 = peak_attack * 0.90
    indices10 = np.flatnonzero(env[onset_index:attack_end] >= threshold10)
    indices90 = np.flatnonzero(env[onset_index:attack_end] >= threshold90)
    attack = 0.028
    if len(indices10) and len(indices90):
        attack = float(np.clip((indices90[0] - indices10[0]) * env_step, 0.003, 0.18))
    decay_t20 = decay_fit_t20(env, env_step, peak_idx)

    f0_expected = expected_frequency(midi)
    # Longer analysis windows resolve low piano strings; high notes keep short windows.
    stable_window = float(np.clip(48.0 / f0_expected, 0.24, 1.50))
    # Partial magnitude and residual-noise windows need fewer periods than the
    # high-resolution tuning window. Keep five bass cycles but shorten treble
    # analysis to capture hammer-driven spectral evolution.
    partial_window, frequency_window = partial_analysis_windows(f0_expected)
    stable_centre = min(
        onset_s + max(0.34, stable_window * 0.70),
        max(onset_s + stable_window * 0.50, len(mono) / sr - stable_window * 0.50),
    )
    stable_analysis_centre = stable_centre
    stable_analysis_window = stable_window
    stable = fft_profile(mono, sr, stable_analysis_centre, stable_analysis_window)
    if stable is None:
        stable_analysis_centre = max(
            onset_s + 0.06, len(mono) / sr - 0.20
        )
        stable_analysis_window = 0.18
        stable = fft_profile(
            mono, sr, stable_analysis_centre, stable_analysis_window
        )
    if stable is None:
        raise ValueError(f"{name}: insufficient audio for spectral analysis")
    freqs, amp, raw_spectrum, window_sum, stable_phase, stable_start_s = stable
    fundamental = peak_in_band(freqs, amp, f0_expected, max(4.0, f0_expected * 0.075))
    if fundamental is None or fundamental[1] < 1e-7:
        raise ValueError(f"{name}: fundamental not found")
    f0, _, _ = fundamental
    stable_stop_s = min(
        len(mono) / float(sr),
        stable_analysis_centre + 0.5 * stable_analysis_window,
    )
    f0 = refine_frequency_peak(
        mono, sr, stable_start_s, stable_stop_s, f0,
        search_hz=max(2.0 / max(stable_stop_s - stable_start_s, 0.03), 0.5),
    )

    left_stable = fft_profile(left, sr, stable_centre, stable_window)
    right_stable = fft_profile(right, sr, stable_centre, stable_window)
    # Estimate stiff-string inharmonicity from the first low-order partials.
    # Their frequency departures remain within a bounded fraction of the
    # neighboring-partial spacing, avoiding assignment of one spectral peak to
    # two harmonic indices. This estimate then predicts high-order search
    # centres instead of assuming every partial is at h * f0.
    b_values = []
    # The second partial provides the wide-range estimate (B <= 0.25).
    # The third partial is only used for small B, with a narrow interval that
    # cannot capture the second partial when it is strongly stretched.
    for h in range(2, min(3, PARTIAL_COUNT) + 1):
        target = h * f0
        if h == 2:
            bootstrap_tolerance = max(4.0, min(target * 0.40, f0 * 0.72))
        else:
            bootstrap_tolerance = max(4.0, min(target * 0.08, f0 * 0.24))
        picked = peak_in_band(freqs, amp, target, bootstrap_tolerance)
        if picked is None or picked[1] < sample_rms * 0.00015:
            continue
        refined_hz = refine_frequency_peak(
            mono, sr, stable_start_s, stable_stop_s, picked[0],
            search_hz=max(
                2.0 / max(stable_stop_s - stable_start_s, 0.03), 0.5
            ),
        )
        ratio2 = (refined_hz / target) ** 2
        # For f_h = h*f0*sqrt(1 + B*(h*h - 1)), solve directly for B.
        candidate = (ratio2 - 1.0) / max(h * h - 1.0, 1e-9)
        # Keep a small numerical guard above the declared B ceiling:
        # a source exactly at B=0.25 can estimate a few 1e-8 high after
        # float-windowing and frequency refinement. The final model value is
        # still clipped to 0.25 below; this guard only prevents a valid edge
        # measurement from being discarded in favour of the fallback value.
        if 0.0 <= candidate <= 0.2505:
            b_values.append(candidate)
    inharmonicity = float(np.clip(
        statistics.median(b_values) if b_values else 0.0002,
        1e-7, 0.25,
    ))

    def predicted_partial_hz(harmonic: int) -> float:
        return (harmonic * f0 *
                math.sqrt(1.0 + inharmonicity *
                          (harmonic * harmonic - 1.0)))

    stable_partials = []
    for h in range(1, PARTIAL_COUNT + 1):
        target = h * f0
        predicted_hz = predicted_partial_hz(h)
        if predicted_hz >= sr * 0.47:
            stable_partials.append(None)
            continue
        previous_hz = (predicted_partial_hz(h - 1) if h > 1 else 0.0)
        next_hz = (predicted_partial_hz(h + 1)
                   if h < PARTIAL_COUNT else predicted_hz +
                   max(predicted_hz - previous_hz, f0))
        neighbor_spacing = min(
            predicted_hz - previous_hz,
            next_hz - predicted_hz,
        )
        search_tolerance = max(
            4.0, min(predicted_hz * 0.035, neighbor_spacing * 0.42)
        )
        picked = peak_in_band(
            freqs, amp, predicted_hz, search_tolerance
        )
        if picked is None or picked[1] < sample_rms * 0.00015:
            stable_partials.append(None)
            continue
        phz, pamp, _ = picked
        refined_hz = refine_frequency_peak(
            mono, sr, stable_start_s, stable_stop_s, phz,
            search_hz=max(
                2.0 / max(stable_stop_s - stable_start_s, 0.03), 0.5
            ),
        )
        ratio = float(refined_hz / target)
        frequency_correction = float(refined_hz / max(phz, 1e-12))
        if left_stable is not None and right_stable is not None:
            lpk = peak_in_band(
                left_stable[0], left_stable[1], phz,
                max(4.0, phz * 0.025)
            )
            rpk = peak_in_band(
                right_stable[0], right_stable[1], phz,
                max(4.0, phz * 0.025)
            )
            la = lpk[1] if lpk else 0.0
            ra = rpk[1] if rpk else 0.0
            stable_stereo = (ra - la) / max(ra + la, 1e-15)
        else:
            stable_stereo = 0.0
        stable_partials.append({
            "ratio": ratio, "frequency_correction": frequency_correction,
            "amplitude": pamp / sample_rms,
            "stereo": float(np.clip(stable_stereo, -0.85, 0.85))
        })

    left_stable = fft_profile(left, sr, stable_centre, 0.24)
    right_stable = fft_profile(right, sr, stable_centre, 0.24)
    partials = []
    for h, stable_partial in enumerate(stable_partials, start=1):
        if stable_partial is None:
            partials.append(None)
            continue
        centre = h * f0 * stable_partial["ratio"]
        stable_peak = peak_in_band(freqs, amp, centre, max(4.0, centre * 0.025))
        beat_cents, unison_level, secondary_index = two_peak_spread(
            freqs, amp, centre, max(4.0, centre * 0.025)
        )
        if secondary_index is not None:
            secondary_hz = float(freqs[secondary_index])
            refined_secondary_hz = refine_frequency_peak(
                mono, sr, stable_start_s, stable_stop_s, secondary_hz,
                search_hz=max(
                    2.0 / max(stable_stop_s - stable_start_s, 0.03), 0.5
                ),
            )
            primary_hz = h * f0 * stable_partial["ratio"]
            beat_cents = 1200.0 * math.log2(
                max(refined_secondary_hz, 1e-6) / max(primary_hz, 1e-6)
            )
        if left_stable is not None and right_stable is not None:
            lpk = peak_in_band(left_stable[0], left_stable[1], centre, max(4.0, centre * 0.025))
            rpk = peak_in_band(right_stable[0], right_stable[1], centre, max(4.0, centre * 0.025))
            la = lpk[1] if lpk else 0.0
            ra = rpk[1] if rpk else 0.0
            stereo = (ra - la) / max(ra + la, 1e-15)
        else:
            stereo = 0.0
        secondary_phase = 0.0
        if secondary_index is not None:
            secondary_hz = float(freqs[secondary_index])
            secondary_phase = phase_at_spectrum_bin(
                stable_phase[secondary_index], secondary_hz,
                stable_start_s, sr, onset_s
            )
        partials.append({
            "stable_ratio": stable_partial["ratio"],
            "frequency_correction": stable_partial["frequency_correction"],
            "stable_stereo": stable_partial["stereo"],
            "phase": 0.0,
            "secondary_phase": secondary_phase,
            "beat": beat_cents,
            "unison_level": unison_level,
            "amplitude": [],
            "ratio": [],
            "stereo": [],
        })

    partial_tracks = [[] for _ in range(PARTIAL_COUNT)]
    ratio_tracks = [[] for _ in range(PARTIAL_COUNT)]
    stereo_tracks = [[] for _ in range(PARTIAL_COUNT)]
    noise_tracks = [[] for _ in range(len(NOISE_EDGES) - 1)]
    noise_pan_tracks = [[] for _ in range(len(NOISE_EDGES) - 1)]
    residual_stable = None
    residual_stable_left = None
    residual_stable_right = None
    residual_freqs = None

    for time_index, relative_time in enumerate(PARTIAL_TIMES):
        partial_centre = max(relative_time, 0.5 * partial_window)
        profile = fft_profile(mono, sr, onset_s + partial_centre, partial_window)
        # At the beginning of the note, a centred window would extend
        # before the strike. Shift it forward so the first bass-frequency
        # estimate uses the onset-to-window interval rather than a late sustain
        # spectrum. Later points use a centred window around their own time.
        frequency_centre = max(relative_time, 0.5 * frequency_window)
        frequency_profile = fft_profile(
            mono, sr, onset_s + frequency_centre, frequency_window
        )
        if profile is None:
            for h in range(PARTIAL_COUNT):
                partial_tracks[h].append(0.0)
                ratio_tracks[h].append(
                    partials[h]["stable_ratio"] if partials[h] is not None else 1.0)
                stereo_tracks[h].append(
                    partials[h]["stable_stereo"] if partials[h] is not None else 0.0)
            for band in noise_tracks:
                band.append(0.0)
            for band in noise_pan_tracks:
                band.append(0.0)
            continue
        tf, ta, ts, tw, phase_spectrum, window_start_s = profile
        if frequency_profile is not None:
            ff, fa = frequency_profile[0], frequency_profile[1]
        else:
            ff, fa = freqs, amp
        left_profile = fft_profile(left, sr, onset_s + partial_centre, partial_window)
        right_profile = fft_profile(right, sr, onset_s + partial_centre, partial_window)
        residual = ta.copy()
        residual_left = left_profile[1].copy() if left_profile is not None else np.zeros_like(ta)
        residual_right = right_profile[1].copy() if right_profile is not None else np.zeros_like(ta)
        current_frequencies = []
        for h in range(1, PARTIAL_COUNT + 1):
            p = partials[h - 1]
            if p is None:
                partial_tracks[h - 1].append(0.0)
                ratio_tracks[h - 1].append(1.0)
                stereo_tracks[h - 1].append(0.0)
                current_frequencies.append(None)
                continue
            expected_hz = h * f0 * p["stable_ratio"]
            picked = peak_in_band(tf, ta, expected_hz, max(4.0, expected_hz * 0.025))
            if picked is None or picked[1] < sample_rms * 0.00004:
                partial_tracks[h - 1].append(0.0)
                ratio_tracks[h - 1].append(p["stable_ratio"])
                stereo_tracks[h - 1].append(p["stable_stereo"])
                current_frequencies.append(None)
                continue
            phz, amplitude, _ = picked
            envelope_at_time = float(np.interp(
                relative_time, ENVELOPE_TIMES, envelope, left=0.0, right=0.0))
            relative_amplitude = amplitude / max(sample_rms * envelope_at_time, 1e-12)
            partial_tracks[h - 1].append(float(relative_amplitude))
            frequency_peak = peak_in_band(
                ff, fa, expected_hz, max(4.0, expected_hz * 0.025))
            measured_hz = frequency_peak[0] if frequency_peak is not None else phz
            # Carry the high-resolution stable-spectrum correction into every
            # temporal ratio point. This keeps partial motion while removing
            # systematic FFT-bin bias from the entire trajectory.
            ratio_tracks[h - 1].append(float(
                measured_hz / (h * f0) * p["frequency_correction"]
            ))
            if time_index == 0:
                phase_stop_s = min(
                    len(mono) / float(sr), window_start_s + partial_window
                )
                phase_frequency = refine_frequency_peak(
                    mono, sr, window_start_s, phase_stop_s, phz,
                    search_hz=max(
                        2.0 / max(phase_stop_s - window_start_s, 0.03), 0.5
                    ),
                )
                p["phase"] = phase_at_frequency(
                    mono, sr, window_start_s, phase_stop_s,
                    phase_frequency, onset_s
                )
            if left_profile is not None and right_profile is not None:
                left_peak = peak_in_band(left_profile[0], left_profile[1], phz, max(4.0, phz * 0.025))
                right_peak = peak_in_band(right_profile[0], right_profile[1], phz, max(4.0, phz * 0.025))
                left_level = left_peak[1] if left_peak else 0.0
                right_level = right_peak[1] if right_peak else 0.0
                stereo_balance = (right_level - left_level) / max(right_level + left_level, 1e-15)
                if left_peak is not None:
                    radius_left = max(5.0, left_peak[0] * 0.007)
                    residual_left[np.abs(left_profile[0] - left_peak[0]) <= radius_left] = 0.0
                if right_peak is not None:
                    radius_right = max(5.0, right_peak[0] * 0.007)
                    residual_right[np.abs(right_profile[0] - right_peak[0]) <= radius_right] = 0.0
            else:
                stereo_balance = p["stable_stereo"]
            stereo_tracks[h - 1].append(float(np.clip(stereo_balance, -0.85, 0.85)))
            current_frequencies.append(phz)
            radius = max(5.0, phz * 0.007)
            residual[np.abs(tf - phz) <= radius] = 0.0

        residual_power = float(np.sum(residual * residual)) + 1e-30
        for band_index, (lo, hi) in enumerate(zip(NOISE_EDGES[:-1], NOISE_EDGES[1:])):
            mask = (tf >= lo) & (tf < min(hi, sr * 0.5))
            band_rms = math.sqrt(float(np.sum(residual[mask] ** 2)) * 2.0 /
                                 max(float(np.count_nonzero(mask)), 1))
            envelope_at_time = float(np.interp(
                relative_time, ENVELOPE_TIMES, envelope, left=0.0, right=0.0))
            noise_tracks[band_index].append(
                float(band_rms / max(sample_rms * envelope_at_time, 1e-12)))
            left_mask = ((left_profile[0] >= lo) &
                         (left_profile[0] < min(hi, sr * 0.5))) if left_profile is not None else mask
            right_mask = ((right_profile[0] >= lo) &
                          (right_profile[0] < min(hi, sr * 0.5))) if right_profile is not None else mask
            left_band_rms = math.sqrt(
                float(np.sum(residual_left[left_mask] ** 2)) * 2.0 /
                max(float(np.count_nonzero(left_mask)), 1))
            right_band_rms = math.sqrt(
                float(np.sum(residual_right[right_mask] ** 2)) * 2.0 /
                max(float(np.count_nonzero(right_mask)), 1))
            noise_pan = (right_band_rms - left_band_rms) / max(
                right_band_rms + left_band_rms, 1e-15)
            noise_pan_tracks[band_index].append(float(np.clip(noise_pan, -0.85, 0.85)))

        if time_index == BODY_MEASURE_INDEX:
            residual_stable = residual.astype(np.float32)
            residual_stable_left = residual_left.astype(np.float32)
            residual_stable_right = residual_right.astype(np.float32)
            residual_freqs = tf.astype(np.float32)

    # Fill any partial curves for missing partial slots and regularize frequency drift.
    for h, p in enumerate(partials):
        if p is None:
            continue
        ratios = np.asarray(ratio_tracks[h], dtype=np.float64)
        amplitudes = np.asarray(partial_tracks[h], dtype=np.float64)
        valid = amplitudes > 1e-6
        if np.any(valid):
            ratios[~valid] = np.interp(
                np.flatnonzero(~valid), np.flatnonzero(valid), ratios[valid],
                left=ratios[valid][0], right=ratios[valid][-1])
        ratios = np.clip(ratios, p["stable_ratio"] * 0.985, p["stable_ratio"] * 1.015)
        ratio_tracks[h] = ratios.tolist()
        partial_envelope = np.interp(
            PARTIAL_TIMES, ENVELOPE_TIMES, envelope, left=0.0, right=0.0)
        analysis_amplitudes = np.clip(amplitudes, 0.0, 64.0)
        p["decay_t20"], p["decay_fit_points"], p["decay_t20_fitted"] = partial_decay_fit_t20(
            PARTIAL_TIMES, analysis_amplitudes, partial_envelope, decay_t20)
        p["amplitude"] = np.clip(amplitudes, 0.0, 8.0).tolist()
        p["ratio"] = ratio_tracks[h]
        p["stereo"] = np.clip(np.asarray(stereo_tracks[h], dtype=np.float64), -0.85, 0.85).tolist()

    detected_partial_count = sum(1 for partial in partials if partial is not None)
    # Use the same stiff-string prediction as the actual partial search.
    # Counting h*f0 here overstates the searchable bank for strongly
    # inharmonic notes because upper partials can cross the analysis ceiling
    # much earlier than an integer-harmonic model predicts.
    searchable_partial_count = sum(
        1 for harmonic in range(1, PARTIAL_COUNT + 1)
        if predicted_partial_hz(harmonic) < sr * 0.47
    )
    partial_detection_ratio = (
        detected_partial_count / max(searchable_partial_count, 1)
    )

    # Calibrate the additive partial-bank level against the measured note RMS
    # at 330 ms, after the initial modeled attack has developed.
    calibration_time = 0.33
    partial_power = 0.0
    for partial in partials:
        if partial is not None:
            level = float(np.interp(
                calibration_time, PARTIAL_TIMES, partial["amplitude"],
                left=0.0, right=0.0))
            partial_power += level * level
    partial_rms_fraction = math.sqrt(max(0.5 * partial_power, 1e-12))
    sustain_gain = float(np.clip(1.0 / partial_rms_fraction, 0.5, 2.0))

    # Keep the spectral residual for shared modal-pole extraction.
    if residual_stable is None:
        residual_stable = np.zeros(FFT_SIZE // 2 + 1, dtype=np.float32)
        residual_stable_left = np.zeros_like(residual_stable)
        residual_stable_right = np.zeros_like(residual_stable)
        residual_freqs = np.fft.rfftfreq(FFT_SIZE, 1.0 / sr).astype(np.float32)
    stereo_corr = summary["stereo_correlation"]
    mid_rms = summary["mid_rms"]
    side_rms = summary["side_rms"]
    stereo_width_db = db(side_rms / max(mid_rms, 1e-15))
    clipping_fraction = summary["clipping_fraction"]
    spectral_power = np.maximum(amp, 1e-30)
    spectral_centroid = float(np.sum(freqs * spectral_power) /
                              max(float(np.sum(spectral_power)), 1e-30))
    spectral_flatness = float(
        np.exp(np.mean(np.log(spectral_power))) /
        max(float(np.mean(spectral_power)), 1e-30)
    )

    return {
        "file": Path(name).name,
        "midi": midi, "layer": layer, "sha256": sha256_audio_source(payload) if include_source_hash else None,
        "sample_rate": sr, "subtype": info.subtype, "channels": info.channels,
        "analysis_channel": analysis_channel,
        "channel_rms": channel_rms,
        "mid_side_cancellation_db": db(mid_rms / max(sample_rms, 1e-15)),
        "dc_offset": summary["channel_mean"][analysis_channel],
        "clipping_fraction": clipping_fraction,
        "spectral_centroid_hz": spectral_centroid,
        "spectral_flatness": spectral_flatness,
        "frequency_bin_spacing_hz": float(freqs[1] - freqs[0]),
        "stable_fft_window_seconds": stable_window,
        "partial_amplitude_window_seconds": partial_window,
        "frequency_tracking_window_seconds": frequency_window,
        "onset_seconds": onset_s,
        "onset_frame": int(round(onset_s * sr)),
        "duration": len(mono) / float(sr), "sample_rms": sample_rms,
        "analysis_signal_peak": summary["channel_peak"][analysis_channel],
        "peak_dbfs": db(summary["audio_peak"]),
        "pitch_cents": 1200.0 * math.log2(f0 / f0_expected),
        "partial_detected_count": detected_partial_count,
        "partial_searchable_count": searchable_partial_count,
        "partial_detection_ratio": partial_detection_ratio,
        "sustain_gain": sustain_gain,
        "inharmonicity": inharmonicity, "attack": attack, "decay_t20": decay_t20,
        "envelope": envelope.tolist(), "partials": partials,
        "noise": [np.clip(np.asarray(track), 0.0, 8.0).tolist() for track in noise_tracks],
        "noise_stereo": [np.clip(np.asarray(track), -0.85, 0.85).tolist()
                         for track in noise_pan_tracks],
        "stereo_corr": stereo_corr, "stereo_width_db": stereo_width_db,
        "body_freqs": residual_freqs, "body_residual": residual_stable,
        "body_residual_left": residual_stable_left,
        "body_residual_right": residual_stable_right,
    }


def fmt(value: float) -> str:
    x = float(value)
    if not math.isfinite(x) or abs(x) < 1e-30:
        x = 0.0
    text = f"{x:.8g}"
    if "." not in text and "e" not in text.lower():
        text += ".0"
    return text + "f"


def partial_frequency_ratios_for_runtime(values):
    """Clamp generated factory-data ratios to the same limits as .fmpreset."""
    return [
        float(np.clip(
            value, MIN_PARTIAL_FREQUENCY_RATIO, MAX_PARTIAL_FREQUENCY_RATIO
        ))
        for value in values
    ]


def partial_curve_has_energy(values) -> bool:
    """Match the generated float curve's runtime energy threshold."""
    energy = np.float32(0.0)
    for value in values:
        # Round through the exact literal emitted in the C++ header first.
        serialized = np.float32(float(fmt(value)[:-1]))
        energy = np.float32(energy + np.float32(serialized * serialized))
    return bool(energy > np.float32(1e-10))


def percentile(values, q):
    clean = [float(v) for v in values if v is not None and math.isfinite(float(v))]
    return round(float(np.percentile(clean, q)), 5) if clean else None


def select_body_modes(measurements):
    profiles = [m for m in measurements
                if 48 <= m["midi"] <= 84 and m["layer"] in (2, 3, 4)]
    if not profiles:
        # Sparse libraries may contain only one or two velocity layers.
        profiles = [m for m in measurements if 48 <= m["midi"] <= 84]
    if not profiles:
        profiles = list(measurements)
    if not profiles:
        return list(BODY_FALLBACK)
    reference = np.asarray(profiles[0]["body_freqs"], dtype=np.float64)
    spectra = []
    for item in profiles:
        freq = np.asarray(item["body_freqs"], dtype=np.float64)
        spectrum = np.asarray(item["body_residual"], dtype=np.float64)
        if len(freq) == len(reference) and np.allclose(freq, reference):
            spectra.append(spectrum / max(float(np.max(spectrum)), 1e-12))
    if not spectra:
        return list(BODY_FALLBACK)
    aggregate = np.median(np.vstack(spectra), axis=0)
    lo = int(np.searchsorted(reference, 45.0))
    hi = int(np.searchsorted(reference, 2200.0))
    candidates = []
    for idx in range(max(2, lo + 1), min(hi - 1, len(aggregate) - 1)):
        if aggregate[idx] >= aggregate[idx - 1] and aggregate[idx] > aggregate[idx + 1]:
            candidates.append(idx)
    candidates.sort(key=lambda idx: float(aggregate[idx]), reverse=True)
    selected = []
    for idx in candidates:
        hz = float(reference[idx])
        if all(abs(hz - old) >= max(22.0, old * 0.035) for old in selected):
            selected.append(hz)
        if len(selected) == BODY_MODE_COUNT:
            break
    selected.sort()
    for hz in BODY_FALLBACK:
        if len(selected) >= BODY_MODE_COUNT:
            break
        if all(abs(hz - old) >= 22.0 for old in selected):
            selected.append(float(hz))
    return sorted(selected[:BODY_MODE_COUNT])


def create_header(measurements, output: Path, archive_name: str):
    if len(measurements) != 352:
        raise ValueError(f"expected 352 samples, got {len(measurements)}")
    keyed = {(m["midi"], m["layer"]): m for m in measurements}
    expected = {(n, layer) for n in EXPECTED_KEYS for layer in LAYERS}
    if set(keyed) != expected:
        raise ValueError(
            f"missing/extra key-layer pairs: missing={len(expected-set(keyed))}, "
            f"extra={len(set(keyed)-expected)}"
        )
    reference_rms = float(np.median([m["sample_rms"] for m in measurements]))
    body_freqs = select_body_modes(measurements)
    overall_decay = float(np.median([m["decay_t20"] for m in measurements]))
    body_tau = [float(np.clip(overall_decay * (0.16 - 0.0035 * i), 0.08, 0.65))
                for i in range(BODY_MODE_COUNT)]

    lines = [
        "#pragma once",
        "// Generated from all Meta Piano v1.0.1 stereo PCM_24 / 48 kHz source WAVs.",
        "// CC0-1.0 source; generated by tools/generate_meta_piano_data.py.",
        f"// Source archive: {archive_name}",
        "#include <cstddef>",
        "namespace fmvst { namespace pianodata {",
        "inline constexpr int kKeys = 88;",
        "inline constexpr int kLayers = 4;",
        f"inline constexpr int kPartials = {PARTIAL_COUNT};",
        f"inline constexpr int kEnvelopePoints = {len(ENVELOPE_TIMES)};",
        f"inline constexpr int kPartialPoints = {len(PARTIAL_TIMES)};",
        f"inline constexpr int kNoiseBands = {len(NOISE_EDGES) - 1};",
        f"inline constexpr int kBodyModes = {BODY_MODE_COUNT};",
        f"inline constexpr float kReferenceRms = {fmt(reference_rms)};",
        "inline constexpr int kMidi[kKeys] = { " + ", ".join(str(n) for n in EXPECTED_KEYS) + " };",
        "inline constexpr int kVelocity[kLayers] = { 16, 48, 80, 112 };",
        "inline constexpr float kEnvelopeTimes[kEnvelopePoints] = { " +
            ", ".join(fmt(v) for v in ENVELOPE_TIMES) + " };",
        "inline constexpr float kPartialTimes[kPartialPoints] = { " +
            ", ".join(fmt(v) for v in PARTIAL_TIMES) + " };",
        "inline constexpr float kNoiseHz[kNoiseBands + 1] = { " +
            ", ".join(fmt(v) for v in NOISE_EDGES) + " };",
        "inline constexpr float kBodyHz[kBodyModes] = { " +
            ", ".join(fmt(v) for v in body_freqs) + " };",
        "inline constexpr float kBodyTau[kBodyModes] = { " +
            ", ".join(fmt(v) for v in body_tau) + " };",
        "struct Partial { float phase, secondaryPhase, beatCents, unisonLevel, decayT20; float amplitude[kPartialPoints]; float ratio[kPartialPoints]; float stereo[kPartialPoints]; bool hasAmplitude; };",
        "struct Note { float cents, inharmonicity, attack, decayT20, rms, sustainGain, stereoCorr, stereoWidthDb; "
        "float envelope[kEnvelopePoints]; float noise[kNoiseBands][kPartialPoints]; "
        "float noisePan[kNoiseBands][kPartialPoints]; "
        "float bodyAmp[kBodyModes]; float bodyPan[kBodyModes]; Partial partial[kPartials]; };",
        "inline constexpr Note kNotes[kKeys][kLayers] = {",
    ]

    for midi in EXPECTED_KEYS:
        lines.append("  {")
        for layer in LAYERS:
            item = keyed[(midi, layer)]
            residual = np.asarray(item["body_residual"], dtype=np.float64)
            freqs = np.asarray(item["body_freqs"], dtype=np.float64)
            body_amp = []
            for mode in body_freqs:
                radius = max(8.0, mode * 0.025)
                mask = np.abs(freqs - mode) <= radius
                value = float(np.sqrt(np.sum(residual[mask] ** 2) /
                                      max(np.count_nonzero(mask), 1)))
                envelope_at_mode_time = float(np.interp(
                    BODY_MEASURE_TIME, ENVELOPE_TIMES, item["envelope"], left=0.0, right=0.0))
                normalized_mode = value / max(item["sample_rms"] * envelope_at_mode_time, 1e-12)
                body_amp.append(min(0.30, normalized_mode * 0.025))
            item["body_modes"] = body_amp
            body_pan = []
            residual_left = np.asarray(item["body_residual_left"], dtype=np.float64)
            residual_right = np.asarray(item["body_residual_right"], dtype=np.float64)
            for mode in body_freqs:
                radius = max(8.0, mode * 0.025)
                mask = np.abs(freqs - mode) <= radius
                left_level = float(np.sqrt(
                    np.sum(residual_left[mask] ** 2) / max(np.count_nonzero(mask), 1)))
                right_level = float(np.sqrt(
                    np.sum(residual_right[mask] ** 2) / max(np.count_nonzero(mask), 1)))
                body_pan.append(float(np.clip(
                    (right_level - left_level) / max(right_level + left_level, 1e-15),
                    -0.85, 0.85)))
            item["body_pan"] = body_pan
            lines.append("    {")
            scalar_fields = [
                item["pitch_cents"], item["inharmonicity"], item["attack"],
                item["decay_t20"], item["sample_rms"], item["sustain_gain"], item["stereo_corr"],
                item["stereo_width_db"],
            ]
            lines.append("      " + ", ".join(fmt(v) for v in scalar_fields) + ",")
            lines.append("      { " + ", ".join(fmt(v) for v in item["envelope"]) + " },")
            lines.append("      {")
            for band in item["noise"]:
                lines.append("        { " + ", ".join(fmt(min(0.18, v * 0.018)) for v in band) + " },")
            lines.append("      },")
            lines.append("      {")
            for band in item["noise_stereo"]:
                lines.append("        { " + ", ".join(fmt(v) for v in band) + " },")
            lines.append("      },")
            lines.append("      { " + ", ".join(fmt(v) for v in body_amp) + " },")
            lines.append("      { " + ", ".join(fmt(v) for v in body_pan) + " },")
            lines.append("      {")
            for partial in item["partials"]:
                if partial is None:
                    lines.append(
                        "        { 0.0f, 0.0f, 0.0f, 0.0f, 2.5f, { 0.0f }, { " +
                        ", ".join("1.0f" for _ in PARTIAL_TIMES) + " }, { 0.0f }, false },"
                    )
                else:
                    amps = [min(4.0, max(0.0, v)) for v in partial["amplitude"]]
                    ratios = partial_frequency_ratios_for_runtime(partial["ratio"])
                    stereos = partial["stereo"]
                    has_amplitude = partial_curve_has_energy(amps)
                    lines.append(
                        "        { " + fmt(partial["phase"]) + ", " + fmt(partial["secondary_phase"]) + ", " + fmt(partial["beat"]) + ", " + fmt(partial["unison_level"]) + ", " + fmt(partial["decay_t20"]) +
                        ", { " + ", ".join(fmt(v) for v in amps) + " }, { " +
                        ", ".join(fmt(v) for v in ratios) + " }, { " +
                        ", ".join(fmt(v) for v in stereos) + " }, " +
                        ("true" if has_amplitude else "false") + " },"
                    )
            lines.append("      }")
            lines.append("    },")
        lines.append("  },")
    lines += ["};", "} } // namespace fmvst::pianodata", ""]
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines), encoding="utf-8")
    return {
        "samples": len(measurements),
        "reference_rms": reference_rms,
        "body_modes_hz": body_freqs,
        "body_mode_tau_s": body_tau,
        "envelope_points": len(ENVELOPE_TIMES),
        "partial_time_points": len(PARTIAL_TIMES),
        "partial_slots_per_note": PARTIAL_COUNT,
        "noise_bands": len(NOISE_EDGES) - 1,
        "output_bytes": output.stat().st_size,
        "sha256": sha256_audio_source(output),
    }


def download_release(path: Path) -> Path:
    api = f"https://api.github.com/repos/{RELEASE_REPO}/releases/tags/{RELEASE_TAG}"
    req = urllib.request.Request(api, headers={
        "Accept": "application/vnd.github+json",
        "User-Agent": "op1-meta-piano-measurement",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    with urllib.request.urlopen(req, timeout=60) as response:
        release = json.loads(response.read().decode("utf-8"))
    assets = [a for a in release.get("assets", []) if a.get("name") == ASSET_NAME]
    if not assets:
        raise RuntimeError(f"release asset {ASSET_NAME} not found")
    path.parent.mkdir(parents=True, exist_ok=True)
    req = urllib.request.Request(assets[0]["browser_download_url"],
                                 headers={"User-Agent": "op1-meta-piano-measurement"})
    with urllib.request.urlopen(req, timeout=180) as response, path.open("wb") as stream:
        while True:
            chunk = response.read(1024 * 1024)
            if not chunk:
                break
            stream.write(chunk)
    return path


def read_expected_checksums(zf: zipfile.ZipFile) -> dict[str, str]:
    """Read the small release manifest; WAV contents are verified as they are spooled."""
    try:
        manifest = zf.read("SHA256SUMS").decode("utf-8")
    except KeyError:
        return {}
    expected = {}
    for line in manifest.splitlines():
        parts = line.strip().split()
        if len(parts) == 2:
            expected[parts[1].lstrip("*")] = parts[0].lower()
    return expected


def measurement_detail_record(item: dict) -> dict:
    """Build one JSON record for a measured note without copying its data arrays."""
    return {
        "file": item["file"],
        "midi": item["midi"],
        "velocity_layer": item["layer"],
        "sha256": item["sha256"],
        "sample_rate": item["sample_rate"],
        "subtype": item["subtype"],
        "channels": item["channels"],
        "stable_fft_window_seconds": item["stable_fft_window_seconds"],
        "partial_amplitude_window_seconds": item["partial_amplitude_window_seconds"],
        "frequency_tracking_window_seconds": item["frequency_tracking_window_seconds"],
        "onset_seconds": item["onset_seconds"],
        "onset_frame": item["onset_frame"],
        "duration_seconds": item["duration"],
        "peak_dbfs": item["peak_dbfs"],
        "sample_rms": item["sample_rms"],
        "pitch_cents": item["pitch_cents"],
        "partial_detected_count": item["partial_detected_count"],
        "partial_searchable_count": item["partial_searchable_count"],
        "partial_detection_ratio": item["partial_detection_ratio"],
        "sustain_gain": item["sustain_gain"],
        "inharmonicity": item["inharmonicity"],
        "attack_seconds": item["attack"],
        "decay_t20_seconds": item["decay_t20"],
        "stereo_correlation": item["stereo_corr"],
        "stereo_width_db": item["stereo_width_db"],
        "envelope_rms_relative_to_sample_rms": item["envelope"],
        "partials": item["partials"],
        "partial_decay_fit_points": [
            partial["decay_fit_points"] if partial is not None else 0
            for partial in item["partials"]
        ],
        "partial_decay_t20_fitted": [
            partial["decay_t20_fitted"] if partial is not None else False
            for partial in item["partials"]
        ],
        "noise_band_rms_relative_to_sample_rms": item["noise"],
        "noise_band_stereo_balance": item["noise_stereo"],
        "body_mode_excitation": item["body_modes"],
        "body_mode_stereo_balance": item["body_pan"],
    }


def write_measurement_details(
    measurements: list[dict],
    output: Path,
    archive_name: str,
    source_zip_sha256: str,
    body_mode_frequencies_hz,
) -> None:
    """Write the detailed dataset record-by-record to avoid one giant JSON string."""
    output.parent.mkdir(parents=True, exist_ok=True)
    metadata = {
        "source_release": RELEASE_TAG,
        "source_archive": archive_name,
        "source_zip_sha256": source_zip_sha256,
        "measurement_schema": {
            "partial_count": PARTIAL_COUNT,
            "sustain_gain_calibration_time_seconds": 0.33,
            "partial_decay_t20_fit": {
                "start_seconds": 0.20,
                "end_seconds": 10.5,
                "minimum_peak_relative_level": 0.015,
                "minimum_points": 4,
                "fallback": "note_decay_t20",
            },
            "exponential_t20_to_t60_factor": 3.0,
            "partial_amplitude_window_range_seconds": [
                MIN_PARTIAL_WINDOW_SECONDS, TRACK_WINDOW_SECONDS
            ],
            "partial_time_seconds": PARTIAL_TIMES,
            "envelope_time_seconds": ENVELOPE_TIMES,
            "noise_band_edges_hz": NOISE_EDGES,
            "body_mode_frequencies_hz": body_mode_frequencies_hz,
        },
    }
    encoder_options = {
        "separators": (",", ":"),
        "ensure_ascii": False,
        "allow_nan": False,
    }
    with output.open("w", encoding="utf-8") as stream:
        stream.write("{")
        for index, (key, value) in enumerate(metadata.items()):
            if index:
                stream.write(",")
            json.dump(key, stream, ensure_ascii=False)
            stream.write(":")
            json.dump(value, stream, **encoder_options)
        stream.write(',"samples":[')
        for index, item in enumerate(measurements):
            if index:
                stream.write(",")
            json.dump(measurement_detail_record(item), stream, **encoder_options)
        stream.write("]}\n")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", type=Path, help="full Meta Piano WAV release ZIP")
    parser.add_argument("--download", action="store_true")
    parser.add_argument("--cache", type=Path, default=Path(".cache/meta-piano-wav.zip"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--report", type=Path)
    parser.add_argument("--measurements", type=Path,
                        help="optional complete per-key/velocity measurement JSON dataset")
    parser.add_argument("--body-modes", type=Path,
                        help="optional compact body-mode reference metadata for the runtime measurement engine")
    args = parser.parse_args()

    archive = args.input
    if args.download:
        if not args.cache.exists() or args.cache.stat().st_size == 0:
            archive = download_release(args.cache)
        else:
            archive = args.cache
    if archive is None or not archive.is_file():
        raise SystemExit("provide --input <WAV ZIP> or use --download")

    measurements = []
    failures = []
    with zipfile.ZipFile(archive) as zf:
        expected_checksums = read_expected_checksums(zf)
        wav_names = [name for name in zf.namelist() if name.lower().endswith(".wav")]
        with tempfile.TemporaryDirectory(prefix="meta-piano-zip-") as temporary_directory:
            temp_root = Path(temporary_directory)
            for name in wav_names:
                try:
                    expected_sha256 = expected_checksums.get(Path(name).name)
                    measurements.append(
                        analyze_zip_member(zf, name, temp_root, expected_sha256)
                    )
                except Exception as exc:
                    failures.append({"file": name, "error": str(exc)})
    measurements.sort(key=lambda m: (m["midi"], m["layer"]))
    if failures:
        raise RuntimeError(json.dumps(failures[:20], indent=2))
    result = create_header(measurements, args.output, archive.name)
    result["source_release"] = RELEASE_TAG
    result["source_archive"] = archive.name
    if args.body_modes:
        body_metadata = {
            "body_mode_hz": result["body_modes_hz"],
            "body_mode_tau_s": result["body_mode_tau_s"],
            "source_release": RELEASE_TAG,
        }
        args.body_modes.parent.mkdir(parents=True, exist_ok=True)
        args.body_modes.write_text(
            json.dumps(body_metadata, indent=2), encoding="utf-8")
    result["source_zip_sha256"] = sha256_audio_source(archive)
    result["sample_sha256"] = {
        f"{m['midi']}-{m['layer']}": m["sha256"] for m in measurements
    }
    result["summary"] = {
        "duration_s": {
            "median": percentile([m["duration"] for m in measurements], 50),
            "p95": percentile([m["duration"] for m in measurements], 95),
        },
        "attack_ms": {
            "median": percentile([m["attack"] * 1000.0 for m in measurements], 50),
            "p10": percentile([m["attack"] * 1000.0 for m in measurements], 10),
            "p90": percentile([m["attack"] * 1000.0 for m in measurements], 90),
        },
        "pitch_cents": {
            "median": percentile([m["pitch_cents"] for m in measurements], 50),
            "p10": percentile([m["pitch_cents"] for m in measurements], 10),
            "p90": percentile([m["pitch_cents"] for m in measurements], 90),
        },
        "inharmonicity": {
            "median": percentile([m["inharmonicity"] for m in measurements], 50),
            "p10": percentile([m["inharmonicity"] for m in measurements], 10),
            "p90": percentile([m["inharmonicity"] for m in measurements], 90),
        },
        "partial_detection_ratio": {
            "median": percentile([m["partial_detection_ratio"] for m in measurements], 50),
            "p10": percentile([m["partial_detection_ratio"] for m in measurements], 10),
            "p90": percentile([m["partial_detection_ratio"] for m in measurements], 90),
        },
        "sustain_gain": {
            "median": percentile([m["sustain_gain"] for m in measurements], 50),
            "p10": percentile([m["sustain_gain"] for m in measurements], 10),
            "p90": percentile([m["sustain_gain"] for m in measurements], 90),
        },
        "partial_decay_t20_seconds": {
            "median": percentile([
                p["decay_t20"] for m in measurements for p in m["partials"] if p is not None
            ], 50),
            "p10": percentile([
                p["decay_t20"] for m in measurements for p in m["partials"] if p is not None
            ], 10),
            "p90": percentile([
                p["decay_t20"] for m in measurements for p in m["partials"] if p is not None
            ], 90),
        },
        "partial_decay_fit_points": {
            "median": percentile([
                p["decay_fit_points"] for m in measurements for p in m["partials"] if p is not None
            ], 50),
            "p10": percentile([
                p["decay_fit_points"] for m in measurements for p in m["partials"] if p is not None
            ], 10),
            "p90": percentile([
                p["decay_fit_points"] for m in measurements for p in m["partials"] if p is not None
            ], 90),
        },
        "partial_decay_t20_fit_success_ratio": percentile([
            1.0 if p["decay_t20_fitted"] else 0.0
            for m in measurements for p in m["partials"] if p is not None
        ], 50),
        "decay_t20_s": {
            "median": percentile([m["decay_t20"] for m in measurements], 50),
            "p10": percentile([m["decay_t20"] for m in measurements], 10),
            "p90": percentile([m["decay_t20"] for m in measurements], 90),
        },
        "layers": {
            str(layer): {
                "samples": sum(1 for m in measurements if m["layer"] == layer),
                "median_rms_dbfs": percentile(
                    [db(m["sample_rms"]) for m in measurements if m["layer"] == layer], 50),
            } for layer in LAYERS
        },
    }
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if args.measurements:
        write_measurement_details(
            measurements,
            args.measurements,
            archive.name,
            result["source_zip_sha256"],
            result["body_modes_hz"],
        )
        result["measurement_details_file"] = args.measurements.name
        result["measurement_details_bytes"] = args.measurements.stat().st_size
        result["measurement_details_sha256"] = sha256_audio_source(args.measurements)
        if args.report:
            args.report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({k: v for k, v in result.items() if k != "sample_sha256"}, indent=2))
    print(f"Generated {args.output} from {len(measurements)} measured WAV files")


if __name__ == "__main__":
    main()

"""Parameter-only analysis for mechanical events and paired microphone captures.

Source audio is read only by the offline measurement tool. The returned models
contain scalar envelopes, spectral-band measurements, and resonant-mode
parameters; no PCM waveform is retained or written to the runtime library.
"""
from __future__ import annotations

import io
import math
import os
import tempfile
from pathlib import Path
from typing import Any

import numpy as np
import soundfile as sf

from . import LOSSLESS_AUDIO_SUBTYPES


EVENT_ENVELOPE_TIMES = (
    0.000, 0.001, 0.002, 0.003, 0.005, 0.008, 0.012, 0.018,
    0.025, 0.035, 0.050, 0.070, 0.100, 0.140, 0.200, 0.280,
    0.400, 0.550, 0.750, 1.000, 1.300, 1.700, 2.200, 2.800,
)
EVENT_BAND_COUNT = 24
EVENT_MODE_COUNT = 12
MAX_DECODED_EVENT_BYTES = 4 * 1024 ** 3
EVENT_TYPES = frozenset({
    "key_down", "key_up", "hammer", "hammer_return",
    "pedal_sustain_down", "pedal_sustain_up",
    "pedal_sostenuto_down", "pedal_sostenuto_up",
    "pedal_soft_down", "pedal_soft_up",
    "damper_lift", "damper_contact", "damper_return",
    "string_contact", "mechanical", "release",
})


def _read(
    payload: bytes | Path,
    *,
    max_output_bytes: int = MAX_DECODED_EVENT_BYTES,
) -> tuple[np.memmap, int, tempfile.TemporaryDirectory]:
    """Decode an event recording to a temporary float64 map in bounded chunks.

    The caller owns the returned mapping and temporary-directory handle and
    must call _close_audio() before leaving its scope.
    """
    if isinstance(payload, (str, os.PathLike)):
        source_path = Path(os.fspath(payload))
        if not source_path.is_file() or source_path.stat().st_size <= 0:
            raise ValueError("empty event recording")
        source = os.fspath(source_path)
    else:
        if not payload:
            raise ValueError("empty event recording")
        source = io.BytesIO(payload)

    info = sf.info(source)
    if info.subtype not in LOSSLESS_AUDIO_SUBTYPES:
        raise ValueError(
            f"precision event analysis requires linear PCM or IEEE float; got {info.subtype}"
        )
    sample_rate = int(info.samplerate)
    frames = int(info.frames)
    channels = int(info.channels)
    if sample_rate < 22050 or sample_rate > 192000:
        raise ValueError(f"unsupported sample rate: {sample_rate}")
    if channels not in (1, 2) or frames < 64:
        raise ValueError("event recordings must be mono or stereo and non-empty")
    if max_output_bytes <= 0:
        raise ValueError("maximum decoded event size must be positive")
    decoded_bytes = frames * channels * np.dtype(np.float64).itemsize
    if decoded_bytes > max_output_bytes:
        raise ValueError(
            f"decoded event audio requires {decoded_bytes} bytes, exceeding "
            f"the configured limit of {max_output_bytes} bytes"
        )

    temporary_directory = tempfile.TemporaryDirectory(prefix="pure-piano-event-")
    audio = None
    path = Path(temporary_directory.name) / "event-audio-float64.bin"
    try:
        audio = np.memmap(
            path, dtype=np.float64, mode="w+", shape=(frames, channels)
        )
        if isinstance(source, io.BytesIO):
            source.seek(0)
        with sf.SoundFile(source, mode="r") as reader:
            if (
                int(reader.frames) != frames
                or int(reader.channels) != channels
                or int(reader.samplerate) != sample_rate
            ):
                raise ValueError("event source metadata changed between inspection and decode")
            offset = 0
            chunk_frames = 262144
            while offset < frames:
                requested = min(chunk_frames, frames - offset)
                chunk = reader.read(
                    frames=requested, dtype="float64", always_2d=True
                )
                if len(chunk) != requested:
                    raise ValueError(
                        f"event source ended early: expected {frames} frames, "
                        f"read {offset + len(chunk)}"
                    )
                if not np.isfinite(chunk).all():
                    raise ValueError("event recording contains non-finite samples")
                audio[offset:offset + requested] = chunk
                offset += requested
        audio.flush()
        return audio, sample_rate, temporary_directory
    except BaseException:
        if audio is not None:
            try:
                audio._mmap.close()
            except Exception:
                pass
        temporary_directory.cleanup()
        raise


def _close_audio(
    audio: np.memmap, temporary_directory: tempfile.TemporaryDirectory
) -> None:
    """Close a mapped source before removing its temporary directory on Windows."""
    try:
        audio.flush()
    finally:
        try:
            audio._mmap.close()
        finally:
            temporary_directory.cleanup()


def _mono_window(signal: np.ndarray, start: int, length: int) -> np.ndarray:
    """Materialize only a bounded mono window from mono/stereo mapped audio."""
    block = signal[start:start + length]
    if block.ndim == 1:
        return np.asarray(block, dtype=np.float64)
    if block.shape[1] == 1:
        return np.asarray(block[:, 0], dtype=np.float64)
    return 0.5 * (
        np.asarray(block[:, 0], dtype=np.float64)
        + np.asarray(block[:, 1], dtype=np.float64)
    )


def _stereo_statistics(audio: np.ndarray, chunk_frames: int = 262144):
    """Accumulate stable full-recording levels/correlation in bounded chunks."""
    if chunk_frames <= 0:
        raise ValueError("chunk_frames must be positive")
    count = 0
    mean_left = mean_right = 0.0
    square_left = square_right = cross = 0.0
    stereo = audio.ndim == 2 and audio.shape[1] > 1
    for start in range(0, len(audio), chunk_frames):
        block = audio[start:start + chunk_frames]
        left = (
            np.asarray(block[:, 0], dtype=np.float64)
            if block.ndim == 2 else np.asarray(block, dtype=np.float64)
        )
        right = (
            np.asarray(block[:, 1], dtype=np.float64)
            if stereo else left
        )
        chunk_count = len(left)
        if not chunk_count:
            continue
        chunk_mean_left = float(np.mean(left, dtype=np.float64))
        chunk_mean_right = float(np.mean(right, dtype=np.float64))
        centered_left = left - chunk_mean_left
        centered_right = right - chunk_mean_right
        chunk_square_left = float(np.dot(centered_left, centered_left))
        chunk_square_right = float(np.dot(centered_right, centered_right))
        chunk_cross = float(np.dot(centered_left, centered_right))

        combined_count = count + chunk_count
        if count:
            delta_left = chunk_mean_left - mean_left
            delta_right = chunk_mean_right - mean_right
            correction = count * chunk_count / combined_count
            square_left += chunk_square_left + delta_left * delta_left * correction
            square_right += chunk_square_right + delta_right * delta_right * correction
            cross += chunk_cross + delta_left * delta_right * correction
            mean_left += delta_left * chunk_count / combined_count
            mean_right += delta_right * chunk_count / combined_count
        else:
            square_left = chunk_square_left
            square_right = chunk_square_right
            cross = chunk_cross
            mean_left = chunk_mean_left
            mean_right = chunk_mean_right
        count = combined_count

    if count <= 0:
        raise ValueError("event recording contains no samples")
    variance_left = max(0.0, square_left / count)
    variance_right = max(0.0, square_right / count)
    denominator = math.sqrt(variance_left * variance_right)
    correlation = cross / math.sqrt(square_left * square_right) if square_left > 0.0 and square_right > 0.0 else 0.0
    rms_left = math.sqrt(max(0.0, variance_left + mean_left * mean_left))
    rms_right = math.sqrt(max(0.0, variance_right + mean_right * mean_right))
    return rms_left, rms_right, float(np.clip(correlation, -1.0, 1.0)) if stereo else 1.0


def _onset_index(signal: np.ndarray, sample_rate: int) -> int:
    """Find a transient onset using short frame-RMS vectors, not padded PCM."""
    if signal.ndim not in (1, 2) or (signal.ndim == 2 and signal.shape[1] not in (1, 2)):
        raise ValueError("onset input must be mono or stereo audio")
    frame = max(16, int(round(sample_rate * 0.002)))
    count = int(math.ceil(len(signal) / frame))
    rms = np.empty(count, dtype=np.float64)
    frames_per_chunk = 8192
    for first_frame in range(0, count, frames_per_chunk):
        frame_count = min(frames_per_chunk, count - first_frame)
        start = first_frame * frame
        stop = min(len(signal), start + frame_count * frame)
        block = signal[start:stop]
        if block.ndim == 2:
            mono = (
                np.asarray(block[:, 0], dtype=np.float64)
                if block.shape[1] == 1 else
                0.5 * (
                    np.asarray(block[:, 0], dtype=np.float64)
                    + np.asarray(block[:, 1], dtype=np.float64)
                )
            )
        else:
            mono = np.asarray(block, dtype=np.float64)
        required = frame_count * frame - len(mono)
        if required:
            mono = np.pad(mono, (0, required))
        rms[first_frame:first_frame + frame_count] = np.sqrt(
            np.mean(mono.reshape(frame_count, frame) ** 2, axis=1) + 1e-30
        )
    peak = float(np.max(rms))
    floor = float(np.percentile(rms, 20))
    threshold = max(floor * 3.5, peak * 0.025, 1e-7)
    candidates = np.flatnonzero(rms >= threshold)
    if not len(candidates) or peak < 1e-7:
        raise ValueError("could not detect a transient onset")
    return max(0, int(candidates[0]) * frame - int(round(sample_rate * 0.003)))


def _rms_curve(signal: np.ndarray, sample_rate: int) -> list[float]:
    values = []
    window = max(16, int(round(sample_rate * 0.004)))
    half = window // 2
    for seconds in EVENT_ENVELOPE_TIMES:
        center = int(round(seconds * sample_rate))
        start = min(max(0, center - half), max(0, len(signal) - window))
        block = signal[start:min(len(signal), start + window)]
        if not len(block):
            values.append(0.0)
        else:
            values.append(float(np.sqrt(np.mean(block * block) + 1e-30)))
    peak = max(values, default=0.0)
    return [float(min(8.0, v / max(peak, 1e-12))) for v in values]


def _decay_t20(envelope: np.ndarray, frame_seconds: float, peak: float) -> float:
    if peak <= 1e-12 or len(envelope) < 5:
        return 0.10
    indices = np.flatnonzero((envelope <= peak * 0.1) & (envelope >= peak * 0.001))
    if len(indices) < 3:
        return float(np.clip(len(envelope) * frame_seconds, 0.015, 3.0))
    x = indices.astype(np.float64) * frame_seconds
    y = 20.0 * np.log10(np.maximum(envelope[indices] / peak, 1e-12))
    slope = float(np.polyfit(x, y, 1)[0])
    return float(np.clip(-20.0 / slope, 0.015, 8.0)) if slope < -1e-6 else 3.0


def _spectral_features(signal: np.ndarray, sample_rate: int) -> dict[str, Any]:
    length = min(len(signal), int(sample_rate * 2.8))
    segment = np.asarray(signal[:length], dtype=np.float64)
    if len(segment) < 64:
        raise ValueError("transient is too short for spectral analysis")
    segment = segment - np.mean(segment)
    window = np.hanning(len(segment))
    n_fft = 1 << int(math.ceil(math.log2(max(256, len(segment)))))
    spectrum = np.abs(np.fft.rfft(segment * window, n=n_fft))
    frequencies = np.fft.rfftfreq(n_fft, 1.0 / sample_rate)
    power = spectrum * spectrum
    edges = np.geomspace(35.0, min(18000.0, sample_rate * 0.44), EVENT_BAND_COUNT + 1)
    centers = np.sqrt(edges[:-1] * edges[1:])
    band_energy = []
    for low, high in zip(edges[:-1], edges[1:]):
        mask = (frequencies >= low) & (frequencies < high)
        band_energy.append(float(np.sqrt(np.sum(power[mask]) + 1e-30)))
    band_total = max(math.sqrt(float(np.sum(power))), 1e-15)
    band_gain = [float(min(4.0, value / band_total)) for value in band_energy]

    positive = frequencies > 0.0
    total = float(np.sum(power[positive]) + 1e-30)
    centroid = float(np.sum(frequencies[positive] * power[positive]) / total)
    flatness = float(np.exp(np.mean(np.log(power[positive] + 1e-30))) /
                     max(np.mean(power[positive]), 1e-30))

    peaks = []
    if len(spectrum) > 4:
        local = np.flatnonzero(
            (spectrum[1:-1] > spectrum[:-2]) &
            (spectrum[1:-1] >= spectrum[2:])
        ) + 1
        local = [int(i) for i in local
                 if frequencies[i] >= 40.0 and frequencies[i] <= sample_rate * 0.44]
        local.sort(key=lambda i: spectrum[i], reverse=True)
        for index in local:
            if len(peaks) >= EVENT_MODE_COUNT:
                break
            amplitude = float(spectrum[index] / max(np.max(spectrum), 1e-15))
            if amplitude < 0.035:
                continue
            half_power = spectrum[index] * 0.70710678118
            left = index
            right = index
            while left > 1 and spectrum[left] > half_power:
                left -= 1
            while right < len(spectrum) - 2 and spectrum[right] > half_power:
                right += 1
            bandwidth = max(float(frequencies[right] - frequencies[left]),
                            float(sample_rate) / n_fft)
            frequency = float(frequencies[index])
            q = float(np.clip(frequency / bandwidth, 0.5, 120.0))
            peaks.append({
                "frequency_hz": frequency,
                "relative_amplitude": amplitude,
                "q": q,
            })
    return {
        "band_centers_hz": [float(v) for v in centers],
        "band_gains": band_gain,
        "spectral_centroid_hz": centroid,
        "spectral_flatness": float(np.clip(flatness, 0.0, 1.0)),
        "modes": peaks,
    }


def analyze_event(payload: bytes | Path, event_type: str) -> dict[str, Any]:
    """Measure one mechanical/acoustic event into a compact parametric model."""
    event = str(event_type).strip().lower()
    if event not in EVENT_TYPES:
        raise ValueError(f"unsupported event type: {event_type!r}")
    audio, sample_rate, temporary_directory = _read(payload)
    try:
        return _analyze_event_audio(audio, sample_rate, event)
    finally:
        _close_audio(audio, temporary_directory)


def _analyze_event_audio(
    audio: np.ndarray, sample_rate: int, event: str
) -> dict[str, Any]:
    left = audio[:, 0]
    right = audio[:, 1] if audio.shape[1] > 1 else left
    onset = _onset_index(audio, sample_rate)
    aligned = audio[onset:]
    duration = min(len(aligned) / sample_rate, 2.8)
    analysis_length = max(64, min(len(aligned), int(round(duration * sample_rate))))
    mid_aligned = _mono_window(aligned, 0, analysis_length)
    env = _rms_curve(mid_aligned, sample_rate)
    frame = max(16, int(round(sample_rate * 0.002)))
    frame_count = int(math.ceil(len(mid_aligned) / frame))
    padded = np.zeros(frame_count * frame, dtype=np.float64)
    padded[:len(mid_aligned)] = mid_aligned
    frame_rms = np.sqrt(np.mean(padded.reshape(frame_count, frame) ** 2, axis=1) + 1e-30)
    peak = float(np.max(frame_rms))
    decay = _decay_t20(frame_rms, frame / sample_rate, peak)
    spectral = _spectral_features(mid_aligned, sample_rate)

    # Fit a separate decay trajectory and stereo-energy centroid for every
    # logarithmic band, rather than repeating broadband T20 24 times.
    band_edges = np.geomspace(
        35.0, min(18000.0, sample_rate * 0.44), EVENT_BAND_COUNT + 1
    )
    frame_length = max(128, int(round(sample_rate * 0.020)))
    hop = max(64, int(round(sample_rate * 0.010)))
    fft_size = 1 << int(math.ceil(math.log2(frame_length * 4)))
    window = np.hanning(frame_length)
    frequencies = np.fft.rfftfreq(fft_size, 1.0 / sample_rate)
    band_curves = [[] for _ in range(EVENT_BAND_COUNT)]
    left_energy = np.zeros(EVENT_BAND_COUNT, dtype=np.float64)
    right_energy = np.zeros(EVENT_BAND_COUNT, dtype=np.float64)
    left_signal = np.asarray(aligned[:analysis_length, 0], dtype=np.float64)
    right_signal = np.asarray(
        aligned[:analysis_length, 1] if aligned.shape[1] > 1 else left_signal,
        dtype=np.float64,
    )
    padded_length = analysis_length + frame_length
    left_padded = np.pad(left_signal, (0, padded_length - len(left_signal)))
    right_padded = np.pad(right_signal, (0, padded_length - len(right_signal)))
    band_masks = [
        (frequencies >= low) & (frequencies < high)
        for low, high in zip(band_edges[:-1], band_edges[1:])
    ]
    for start in range(0, analysis_length, hop):
        left_frame = left_padded[start:start + frame_length] * window
        right_frame = right_padded[start:start + frame_length] * window
        mid_frame = 0.5 * (left_frame + right_frame)
        spectrum = np.abs(np.fft.rfft(mid_frame, n=fft_size))
        left_spectrum = np.abs(np.fft.rfft(left_frame, n=fft_size))
        right_spectrum = np.abs(np.fft.rfft(right_frame, n=fft_size))
        for band_index, mask in enumerate(band_masks):
            if not np.any(mask):
                band_curves[band_index].append(0.0)
                continue
            band_curves[band_index].append(float(
                np.sqrt(np.mean(spectrum[mask] ** 2) + 1e-30)
            ))
            left_energy[band_index] += float(np.sum(left_spectrum[mask] ** 2))
            right_energy[band_index] += float(np.sum(right_spectrum[mask] ** 2))

    band_decay = []
    band_pan = []
    frame_seconds = hop / sample_rate
    for band_index in range(EVENT_BAND_COUNT):
        curve = np.asarray(band_curves[band_index], dtype=np.float64)
        peak_band = float(np.max(curve)) if curve.size else 0.0
        band_decay.append(_decay_t20(curve, frame_seconds, peak_band))
        left_level = math.sqrt(float(left_energy[band_index]) + 1e-30)
        right_level = math.sqrt(float(right_energy[band_index]) + 1e-30)
        band_pan.append(float(np.clip(
            (right_level - left_level) /
            max(right_level + left_level, 1e-15), -0.95, 0.95
        )))
    l_rms, r_rms, corr = _stereo_statistics(aligned)
    width_db = float(20.0 * math.log10(max((l_rms + r_rms) / max(abs(l_rms - r_rms), 1e-12), 1e-6)))
    return {
        "event_type": event,
        "sample_rate_hz": sample_rate,
        "duration_seconds": float(duration),
        "onset_preroll_samples": int(onset),
        "onset_delay_seconds": float(onset / sample_rate),
        "attack_seconds": float(np.clip(0.004, 0.0001, 0.2)),
        "decay_t20_seconds": decay,
        "peak_rms": peak,
        "envelope_times_seconds": list(EVENT_ENVELOPE_TIMES),
        "envelope": env,
        "band_decay_t20_seconds": band_decay,
        "band_pan": band_pan,
        "stereo_correlation": corr,
        "stereo_width_db": width_db,
        **spectral,
        "contains_pcm_audio": False,
    }




def _estimate_relative_delay_samples(
    reference: np.ndarray, target: np.ndarray, sample_rate: int
) -> float:
    """Estimate target arrival relative to reference with sub-frame precision."""
    ref_onset = _onset_index(reference, sample_rate)
    target_onset = _onset_index(target, sample_rate)
    start = max(0, min(ref_onset, target_onset) - int(round(sample_rate * 0.005)))
    length = min(
        int(round(sample_rate * 0.25)),
        len(reference) - start,
        len(target) - start,
    )
    if length < 256:
        raise ValueError("paired microphone captures are too short for delay estimation")
    ref = _mono_window(reference, start, length).copy()
    dst = _mono_window(target, start, length).copy()
    ref -= np.mean(ref)
    dst -= np.mean(dst)
    if float(np.dot(ref, ref)) <= 1e-20 or float(np.dot(dst, dst)) <= 1e-20:
        raise ValueError("paired microphone capture has insufficient signal energy")
    fft_size = 1 << int(math.ceil(math.log2(2 * length - 1)))
    cross = np.fft.irfft(
        np.conj(np.fft.rfft(ref, n=fft_size)) *
        np.fft.rfft(dst, n=fft_size), n=fft_size
    )
    maximum_lag = min(int(round(sample_rate * 0.050)), length - 1)
    correlations = np.concatenate((
        cross[fft_size - maximum_lag:], cross[:maximum_lag + 1]
    ))
    lags = np.arange(-maximum_lag, maximum_lag + 1, dtype=np.float64)
    peak = int(np.argmax(correlations))
    lag = float(lags[peak])
    if 0 < peak < len(correlations) - 1:
        left, center, right = map(float, correlations[peak - 1:peak + 2])
        denominator = left - 2.0 * center + right
        if abs(denominator) > 1e-20:
            lag += float(np.clip(
                0.5 * (left - right) / denominator, -0.5, 0.5
            ))
    return lag

def compare_microphone_captures(
    reference_payload: bytes | Path, target_payload: bytes | Path
) -> dict[str, Any]:
    """Estimate a target microphone transfer using file-backed source audio."""
    reference, ref_rate, reference_temporary = _read(reference_payload)
    try:
        target, target_rate, target_temporary = _read(target_payload)
        try:
            return _compare_microphone_audio(
                reference, ref_rate, target, target_rate
            )
        finally:
            _close_audio(target, target_temporary)
    finally:
        _close_audio(reference, reference_temporary)


def _compare_microphone_audio(
    reference: np.ndarray,
    ref_rate: int,
    target: np.ndarray,
    target_rate: int,
) -> dict[str, Any]:
    if ref_rate != target_rate:
        raise ValueError("paired microphone captures must use the same sample rate")
    relative_delay_samples = _estimate_relative_delay_samples(
        reference, target, ref_rate
    )
    common_start = max(
        0,
        min(_onset_index(reference, ref_rate), _onset_index(target, target_rate))
        - int(round(ref_rate * 0.005)),
    )
    ref_segment = reference[common_start:]
    target_segment = target[common_start:]
    length = min(len(ref_segment), len(target_segment), int(ref_rate * 2.8))
    if length < 256:
        raise ValueError("paired microphone captures do not overlap for long enough")
    ref_mono = _mono_window(ref_segment, 0, length)
    target_mono = _mono_window(target_segment, 0, length)
    ref_rms = float(np.sqrt(np.mean(ref_mono * ref_mono) + 1e-30))
    target_rms = float(np.sqrt(np.mean(target_mono * target_mono) + 1e-30))
    relative_gain_db = float(20.0 * math.log10(max(target_rms, 1e-15) /
                                                   max(ref_rms, 1e-15)))
    n_fft = 1 << int(math.ceil(math.log2(max(512, length))))
    window = np.hanning(length)
    ref_spec = np.abs(np.fft.rfft(ref_mono * window, n=n_fft))
    target_spec = np.abs(np.fft.rfft(target_mono * window, n=n_fft))
    frequencies = np.fft.rfftfreq(n_fft, 1.0 / ref_rate)
    edges = np.geomspace(35.0, min(18000.0, ref_rate * 0.44), EVENT_BAND_COUNT + 1)
    relative_bands = []
    for low, high in zip(edges[:-1], edges[1:]):
        mask = (frequencies >= low) & (frequencies < high)
        ref_level = float(np.sqrt(np.sum(ref_spec[mask] ** 2) + 1e-30))
        target_level = float(np.sqrt(np.sum(target_spec[mask] ** 2) + 1e-30))
        band_db = 20.0 * math.log10(max(target_level, 1e-15) /
                                    max(ref_level, 1e-15))
        relative_bands.append(float(np.clip(band_db - relative_gain_db, -36.0, 36.0)))
    correlation = float(np.corrcoef(ref_mono, target_mono)[0, 1])
    if not math.isfinite(correlation):
        correlation = 0.0
    return {
        "relative_gain_db": relative_gain_db,
        "relative_delay_ms": float(relative_delay_samples * 1000.0 / ref_rate),
        "band_centers_hz": [float(v) for v in np.sqrt(edges[:-1] * edges[1:])],
        "relative_band_gain_db": relative_bands,
        "correlation": float(np.clip(correlation, -1.0, 1.0)),
        "sample_rate_hz": ref_rate,
        "contains_pcm_audio": False,
    }

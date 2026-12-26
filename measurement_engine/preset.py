"""Versioned PURE PIANO measured-preset writer.

The .fmpreset payload contains only scalar acoustic model parameters. It does
not contain source audio, sample chunks, or Kontakt instrument content.
Version 3 replaces the fixed four-layer index with actual MIDI velocity values.
"""
from __future__ import annotations

import hashlib
import json
import math
import statistics
import struct
from pathlib import Path
from typing import Optional

import numpy as np

from . import MIN_PARTIAL_FREQUENCY_RATIO, MAX_PARTIAL_FREQUENCY_RATIO

LEGACY_MAGIC = b"FMVSTP1\0"
MAGIC = b"FMVSTP3\0"
ACOUSTIC_MAGIC = b"FMVSTP4\0"
VERSION = 3
ACOUSTIC_VERSION = 4
EVENT_TYPE_IDS = {
    "key_down": 0, "key_up": 1, "hammer": 2, "hammer_return": 3,
    "pedal_sustain_down": 4, "pedal_sustain_up": 5,
    "pedal_sostenuto_down": 6, "pedal_sostenuto_up": 7,
    "pedal_soft_down": 8, "pedal_soft_up": 9,
    "damper_lift": 10, "damper_contact": 11, "damper_return": 12,
    "string_contact": 13, "mechanical": 14, "release": 15,
}
KEYS = 88
LEGACY_LAYERS = 4
VELOCITY_CENTERS = (16, 48, 80, 112)
MAX_VELOCITY_PROFILES = 127
PARTIALS = 128
ENVELOPE_POINTS = 27
PARTIAL_POINTS = 22
NOISE_BANDS = 10
BODY_MODES = 24
ENVELOPE_TIMES = (0.000, 0.005, 0.010, 0.015, 0.020, 0.030, 0.040, 0.055, 0.075,
                  0.100, 0.140, 0.200, 0.280, 0.400, 0.560, 0.800, 1.200, 1.800,
                  2.600, 3.800, 5.500, 8.000, 10.0, 12.0, 14.0, 16.0, 18.0)
BODY_MEASURE_TIME = 0.920

def _f32(stream, value: float) -> None:
    value = float(value)
    if not math.isfinite(value):
        raise ValueError("preset contains a non-finite measurement")
    stream.write(struct.pack("<f", value))

def _u32(stream, value: int) -> None:
    stream.write(struct.pack("<I", int(value)))

def _fixed_floats(stream, values, expected: int, label: str) -> None:
    if len(values) != expected:
        raise ValueError(f"{label}: expected {expected} values, got {len(values)}")
    for value in values:
        _f32(stream, value)


def _sha256_file(path: Path, chunk_bytes: int = 1024 * 1024) -> str:
    """Hash a generated preset incrementally without loading the file into RAM."""
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(chunk_bytes), b""):
            digest.update(chunk)
    return digest.hexdigest()



def _write_utf8(stream, value: str, limit: int, label: str) -> None:
    encoded = str(value or "").encode("utf-8")
    if len(encoded) > limit:
        raise ValueError(f"{label} exceeds {limit} UTF-8 bytes")
    _u32(stream, len(encoded))
    stream.write(encoded)


def _write_acoustic_models(stream, metadata: dict) -> tuple[int, int]:
    events = list(metadata.get("event_takes", []))
    microphones = list(metadata.get("microphones", []))
    if len(events) > 65536 or len(microphones) > 64:
        raise ValueError("acoustic data exceeds supported event/microphone counts")

    for event in events:
        event_type = str(event.get("event_type", "")).strip().lower()
        if event_type not in EVENT_TYPE_IDS:
            raise ValueError(f"unsupported acoustic event type: {event_type!r}")
        midi = int(event.get("midi", 0) or 0)
        velocity = int(event.get("velocity", 0) or 0)
        variant = int(event.get("variant_index", 0) or 0)
        if midi and not 21 <= midi <= 108:
            raise ValueError("event MIDI must be zero or 21-108")
        if velocity and not 1 <= velocity <= 127:
            raise ValueError("event velocity must be zero or 1-127")
        if not 0 <= variant <= 65535:
            raise ValueError("event variant index is outside the supported range")

        _u32(stream, EVENT_TYPE_IDS[event_type])
        _u32(stream, midi)
        _u32(stream, velocity)
        _u32(stream, variant)
        _f32(stream, np.clip(float(event.get("peak_rms", 0.0)), 0.0, 4.0))
        _f32(stream, np.clip(float(event.get("onset_delay_seconds", 0.0)), 0.0, 3.0))
        _f32(stream, np.clip(float(event.get("duration_seconds", 0.25)), 0.001, 12.0))
        _f32(stream, np.clip(float(event.get("decay_t20_seconds", 0.12)), 0.01, 8.0))

        times = list(event.get("envelope_times_seconds", []))
        envelope = list(event.get("envelope", []))
        if len(times) != len(envelope) or len(times) > 24:
            raise ValueError("invalid acoustic event envelope dimensions")
        previous = -1.0
        for value in times:
            value = float(value)
            if not math.isfinite(value) or value < 0.0 or value <= previous:
                raise ValueError("event envelope times must be finite and strictly increasing")
            previous = value
        _u32(stream, len(times))
        _fixed_floats(stream, times, len(times), "event envelope times")
        _fixed_floats(
            stream, [np.clip(float(value), 0.0, 8.0) for value in envelope],
            len(envelope), "event envelope",
        )

        centers = list(event.get("band_centers_hz", []))
        gains = list(event.get("band_gains", []))
        decays = list(event.get("band_decay_t20_seconds", []))
        pans = list(event.get("band_pan", [0.0] * len(centers)))
        if not (len(centers) == len(gains) == len(decays) == len(pans)) or len(centers) > 24:
            raise ValueError("invalid acoustic event spectral-band dimensions")
        _u32(stream, len(centers))
        for center, gain, decay, pan in zip(centers, gains, decays, pans):
            _f32(stream, np.clip(float(center), 20.0, 86000.0))
            _f32(stream, np.clip(float(gain), 0.0, 4.0))
            _f32(stream, np.clip(float(decay), 0.01, 8.0))
            _f32(stream, np.clip(float(pan), -0.95, 0.95))

        modes = list(event.get("modes", []))[:12]
        _u32(stream, len(modes))
        for mode in modes:
            _f32(stream, np.clip(float(mode.get("frequency_hz", 1000.0)), 20.0, 86000.0))
            _f32(stream, np.clip(float(mode.get("relative_amplitude", 0.0)), 0.0, 1.0))
            _f32(stream, np.clip(float(mode.get("q", 8.0)), 0.5, 120.0))
            _f32(stream, np.clip(float(mode.get("pan", 0.0)), -0.95, 0.95))

    for microphone in microphones:
        _write_utf8(stream, microphone.get("id"), 64, "microphone id")
        _write_utf8(stream, microphone.get("type"), 64, "microphone type")
        _write_utf8(stream, microphone.get("model"), 128, "microphone model")
        _write_utf8(stream, microphone.get("directivity"), 64, "microphone directivity")
        _write_utf8(stream, microphone.get("position"), 128, "microphone position")
        _f32(stream, np.clip(float(microphone.get("distance_m", 0.0) or 0.0), 0.0, 1000.0))
        _f32(stream, np.clip(float(microphone.get("azimuth_deg", 0.0) or 0.0), -360.0, 360.0))
        _f32(stream, np.clip(float(microphone.get("elevation_deg", 0.0) or 0.0), -90.0, 90.0))
        _u32(stream, 1 if microphone.get("is_reference", False) else 0)
        _f32(stream, np.clip(float(microphone.get("relative_gain_db", 0.0)), -48.0, 24.0))
        _f32(stream, np.clip(float(microphone.get("relative_delay_ms", 0.0)), -1000.0, 1000.0))
        centers = list(microphone.get("band_centers_hz", []))
        gains = list(microphone.get("relative_band_gain_db", []))
        if len(centers) != len(gains) or len(centers) > 24:
            raise ValueError("invalid microphone transfer-curve dimensions")
        _u32(stream, len(centers))
        for center, gain in zip(centers, gains):
            _f32(stream, np.clip(float(center), 20.0, 86000.0))
            _f32(stream, np.clip(float(gain), -36.0, 36.0))
    return len(events), len(microphones)

def _body_parameters(item, body_modes):
    residual = np.asarray(item["body_residual"], dtype=np.float64)
    freqs = np.asarray(item["body_freqs"], dtype=np.float64)
    residual_left = np.asarray(item["body_residual_left"], dtype=np.float64)
    residual_right = np.asarray(item["body_residual_right"], dtype=np.float64)
    envelope_at_mode_time = float(np.interp(
        BODY_MEASURE_TIME, ENVELOPE_TIMES, item["envelope"], left=0.0, right=0.0))
    sample_rms = max(float(item["sample_rms"]), 1e-12)
    body_amp, body_pan = [], []
    for mode in body_modes:
        radius = max(8.0, float(mode) * 0.025)
        mask = np.abs(freqs - float(mode)) <= radius
        count = max(int(np.count_nonzero(mask)), 1)
        value = float(np.sqrt(np.sum(residual[mask] ** 2) / count))
        normalized = value / max(sample_rms * envelope_at_mode_time, 1e-12)
        body_amp.append(min(0.30, normalized * 0.025))
        left_level = float(np.sqrt(np.sum(residual_left[mask] ** 2) / count))
        right_level = float(np.sqrt(np.sum(residual_right[mask] ** 2) / count))
        body_pan.append(float(np.clip(
            (right_level - left_level) / max(right_level + left_level, 1e-15),
            -0.85, 0.85)))
    return body_amp, body_pan

def write_preset(measurements, output: Path, preset_name: str,
                 body_metadata: Optional[dict] = None,
                 acoustic_metadata: Optional[dict] = None) -> dict:
    if not measurements:
        raise ValueError("no audio profiles were measured")
    keyed = {}
    for item in measurements:
        midi = int(item["midi"])
        layer = int(item.get("layer", 1))
        if not 1 <= layer <= LEGACY_LAYERS:
            raise ValueError(f"invalid compatibility layer: {layer}")
        velocity = int(item.get("velocity", VELOCITY_CENTERS[layer - 1]))
        if not (21 <= midi <= 108 and 1 <= velocity <= 127):
            raise ValueError(
                f"profile outside the 88-key/1-127 velocity map: {(midi, velocity)}"
            )
        key = (midi, velocity)
        if key in keyed:
            raise ValueError(f"duplicate MIDI/velocity profile: {key}")
        keyed[key] = item

    profiles_per_key = {}
    for midi, _velocity in keyed:
        profiles_per_key[midi] = profiles_per_key.get(midi, 0) + 1
    max_profiles_per_key = max(profiles_per_key.values(), default=0)
    if max_profiles_per_key > MAX_VELOCITY_PROFILES:
        raise ValueError("too many velocity profiles for one MIDI key")
    velocity_values = sorted({velocity for _midi, velocity in keyed})
    min_profiles_per_key = min(profiles_per_key.values(), default=0)

    if body_metadata and len(body_metadata.get("body_mode_hz", [])) == BODY_MODES:
        body_modes = [float(v) for v in body_metadata["body_mode_hz"]]
        body_tau = [float(v) for v in body_metadata.get("body_mode_tau_s", [])]
        if len(body_tau) != BODY_MODES:
            body_tau = [0.30] * BODY_MODES
    else:
        from tools import generate_meta_piano_data as source
        body_modes = source.select_body_modes(measurements)
        overall_decay = float(np.median([m["decay_t20"] for m in measurements]))
        body_tau = [float(np.clip(overall_decay * (0.16 - 0.0035 * i), 0.08, 0.65))
                    for i in range(BODY_MODES)]

    if len(body_modes) != BODY_MODES or len(body_tau) != BODY_MODES:
        raise ValueError("invalid body-mode metadata")
    if any(not math.isfinite(v) or v <= 1.0 or v >= 22000.0 for v in body_modes):
        raise ValueError("body-mode frequency outside supported range")
    if any(not math.isfinite(v) or v <= 0.0 or v > 10.0 for v in body_tau):
        raise ValueError("invalid body-mode decay time")

    preserve_factory_body_modes = bool(
        body_metadata and
        body_metadata.get("source_release") == "meta-piano-v1.0.1"
    )

    label = preset_name.strip() or "Measured Tone"
    label_bytes = label.encode("utf-8")
    if len(label_bytes) > 128:
        raise ValueError("preset name must be at most 128 UTF-8 bytes")

    reference_rms = float(np.median([m["sample_rms"] for m in measurements]))
    format_version = ACOUSTIC_VERSION if acoustic_metadata is not None else VERSION
    event_count = len(acoustic_metadata.get("event_takes", [])) if acoustic_metadata else 0
    microphone_count = len(acoustic_metadata.get("microphones", [])) if acoustic_metadata else 0
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("wb") as stream:
        stream.write(ACOUSTIC_MAGIC if format_version == ACOUSTIC_VERSION else MAGIC)
        for value in (format_version, KEYS, max_profiles_per_key, PARTIALS, ENVELOPE_POINTS,
                      PARTIAL_POINTS, NOISE_BANDS, BODY_MODES, len(keyed)):
            _u32(stream, value)
        if format_version == ACOUSTIC_VERSION:
            _u32(stream, event_count)
            _u32(stream, microphone_count)
        _u32(stream, len(label_bytes))
        _u32(stream, 1 if preserve_factory_body_modes else 0)
        stream.write(label_bytes)
        _f32(stream, reference_rms)
        _fixed_floats(stream, body_modes, BODY_MODES, "body-mode frequencies")
        _fixed_floats(stream, body_tau, BODY_MODES, "body-mode decay")

        for (midi, velocity), item in sorted(keyed.items()):
            _u32(stream, midi)
            _u32(stream, velocity)
            scalar = (
                item["pitch_cents"], item["inharmonicity"], item["attack"],
                item["decay_t20"], item["sample_rms"], item["sustain_gain"],
                item["stereo_corr"], item["stereo_width_db"],
            )
            _fixed_floats(stream, scalar, 8, "note scalars")
            _fixed_floats(stream, item["envelope"], ENVELOPE_POINTS, "note envelope")

            noise = item["noise"]
            noise_pan = item["noise_stereo"]
            if len(noise) != NOISE_BANDS or len(noise_pan) != NOISE_BANDS:
                raise ValueError("invalid residual-noise band count")
            for band in noise:
                _fixed_floats(stream, [min(0.18, max(0.0, float(v)) * 0.018)
                                       for v in band],
                              PARTIAL_POINTS, "noise envelope")
            for band in noise_pan:
                _fixed_floats(stream, band, PARTIAL_POINTS, "noise stereo")

            body_amp, body_pan = _body_parameters(item, body_modes)
            _fixed_floats(stream, body_amp, BODY_MODES, "body excitation")
            _fixed_floats(stream, body_pan, BODY_MODES, "body stereo")

            partials = item["partials"]
            if len(partials) != PARTIALS:
                raise ValueError("invalid partial count")
            for partial in partials:
                if partial is None:
                    _fixed_floats(stream, (0.0, 0.0, 0.0, 0.0, 2.5), 5,
                                  "empty partial scalars")
                    _fixed_floats(stream, [0.0] * PARTIAL_POINTS, PARTIAL_POINTS,
                                  "empty partial amplitude")
                    _fixed_floats(stream, [1.0] * PARTIAL_POINTS, PARTIAL_POINTS,
                                  "empty partial ratio")
                    _fixed_floats(stream, [0.0] * PARTIAL_POINTS, PARTIAL_POINTS,
                                  "empty partial stereo")
                    _u32(stream, 0)
                else:
                    _fixed_floats(stream, (
                        partial["phase"], partial["secondary_phase"], partial["beat"],
                        partial["unison_level"], partial["decay_t20"],
                    ), 5, "partial scalars")
                    amps = [min(4.0, max(0.0, float(v))) for v in partial["amplitude"]]
                    ratios = [float(np.clip(
                        v, MIN_PARTIAL_FREQUENCY_RATIO,
                        MAX_PARTIAL_FREQUENCY_RATIO))
                              for v in partial["ratio"]]
                    stereos = [float(np.clip(v, -0.85, 0.85)) for v in partial["stereo"]]
                    _fixed_floats(stream, amps, PARTIAL_POINTS, "partial amplitude")
                    _fixed_floats(stream, ratios, PARTIAL_POINTS, "partial ratio")
                    _fixed_floats(stream, stereos, PARTIAL_POINTS, "partial stereo")
                    has_energy = sum(v * v for v in amps) > 1e-10
                    _u32(stream, 1 if has_energy else 0)

        if format_version == ACOUSTIC_VERSION:
            actual_events, actual_microphones = _write_acoustic_models(
                stream, acoustic_metadata or {}
            )
            if actual_events != event_count or actual_microphones != microphone_count:
                raise ValueError("acoustic model counts changed while serializing")

    digest = _sha256_file(output)
    key_coverage = len({midi for midi, _ in keyed})
    velocity_profiles_per_key = {
        str(midi): count for midi, count in sorted(profiles_per_key.items())
    }
    profile_quality = []
    for item in measurements:
        partials = [p for p in item.get("partials", []) if p is not None]
        decay_fitted = sum(1 for p in partials if p.get("decay_t20_fitted", False))
        frequency_corrections = [
            1200.0 * math.log2(max(float(p.get("frequency_correction", 1.0)), 1e-12))
            for p in partials
        ]
        partial_frequency_ratios = [
            float(p.get("stable_ratio", 1.0)) for p in partials
        ]
        profile_quality.append({
            "midi": int(item["midi"]),
            "layer": int(item.get("layer", 1)),
            "velocity": int(item.get("velocity", VELOCITY_CENTERS[int(item.get("layer", 1)) - 1])),
            "sample_rate_hz": int(item.get("sample_rate", 0)),
            "sample_subtype": str(item.get("subtype", "unknown")),
            "channels": int(item.get("channels", 0)),
            "analysis_channel": str(item.get("analysis_channel", "unknown")),
            "peak_dbfs": float(item.get("peak_dbfs", 0.0)),
            "clipping_fraction": float(item.get("clipping_fraction", 0.0)),
            "dc_offset": float(item.get("dc_offset", 0.0)),
            "dc_offset_to_rms": abs(float(item.get("dc_offset", 0.0))) /
                                max(float(item.get("sample_rms", 0.0)), 1e-15),
            "spectral_centroid_hz": float(item.get("spectral_centroid_hz", 0.0)),
            "spectral_flatness": float(item.get("spectral_flatness", 0.0)),
            "mid_side_cancellation_db": float(item.get("mid_side_cancellation_db", 0.0)),
            "frequency_bin_spacing_hz": float(item.get("frequency_bin_spacing_hz", 0.0)),
            "stable_fft_window_seconds": float(item.get("stable_fft_window_seconds", 0.0)),
            "median_frequency_refinement_cents": (
                float(statistics.median(frequency_corrections))
                if frequency_corrections else 0.0
            ),
            "max_abs_frequency_refinement_cents": (
                float(max(abs(value) for value in frequency_corrections))
                if frequency_corrections else 0.0
            ),
            "partial_detection_ratio": float(item.get("partial_detection_ratio", 0.0)),
            "partial_detected_count": int(item.get("partial_detected_count", len(partials))),
            "partial_searchable_count": int(item.get("partial_searchable_count", PARTIALS)),
            "decay_fit_ratio": decay_fitted / max(len(partials), 1),
            "pitch_cents": float(item.get("pitch_cents", 0.0)),
            "inharmonicity": float(item.get("inharmonicity", 0.0)),
            "partial_frequency_ratio_min": (
                min(partial_frequency_ratios) if partial_frequency_ratios else 1.0
            ),
            "partial_frequency_ratio_max": (
                max(partial_frequency_ratios) if partial_frequency_ratios else 1.0
            ),
            "partial_frequency_ratios_outside_0_90_1_10": sum(
                1 for value in partial_frequency_ratios
                if value < 0.90 or value > 1.10
            ),
            "duration_seconds": float(item.get("duration", 0.0)),
        })
    detection_ratios = [p["partial_detection_ratio"] for p in profile_quality]
    decay_fit_ratios = [p["decay_fit_ratio"] for p in profile_quality]
    recommendations = []
    if any(p["clipping_fraction"] > 1e-5 for p in profile_quality):
        recommendations.append("One or more source recordings contain near-full-scale clipping; re-record or lower the input gain before measurement.")
    if any(p["dc_offset_to_rms"] > 0.01 for p in profile_quality):
        recommendations.append("Review source DC offsets; remove hardware or interface bias before capturing precision measurements.")
    if any(p["mid_side_cancellation_db"] < -12.0 for p in profile_quality):
        recommendations.append("Some stereo sources have strong mid-channel cancellation; inspect microphone polarity and phase alignment.")
    if any(p["duration_seconds"] < 1.0 for p in profile_quality):
        recommendations.append("Some notes are shorter than one second; longer natural tails improve decay and resonance estimation.")
    if key_coverage < 44:
        recommendations.append("Measure more keys across the keyboard, especially bass, middle, and treble registers.")
    if min_profiles_per_key < 10:
        recommendations.append(
            "This library contains fewer than 10 measured velocity profiles on at least one key; "
            "capture more velocity levels for finer dynamic timbre transitions."
        )
    if any(p["partial_frequency_ratios_outside_0_90_1_10"] > 0
           for p in profile_quality):
        recommendations.append("Some samples contain strongly inharmonic partials; check that their high-order resonances are intentional and that the note mapping is correct.")
    if detection_ratios and min(detection_ratios) < 0.35:
        recommendations.append("Review low partial-detection profiles for noise, reverb, short duration, or incorrect key mapping.")
    if decay_fit_ratios and min(decay_fit_ratios) < 0.25:
        recommendations.append("Capture longer note tails so more partial decay curves can be measured.")
    report = {
        "format": "PURE PIANO measured tone preset",
        "format_version": format_version,
        "acoustic_event_count": event_count,
        "microphone_profile_count": microphone_count,
        "preset_name": label,
        "factory_body_modes": preserve_factory_body_modes,
        "source_audio_profiles": len(keyed),
        "key_coverage_count": key_coverage,
        "key_coverage_percent": round(100.0 * key_coverage / KEYS, 2),
        "profile_coverage_percent": round(
            100.0 * len(keyed) / (KEYS * max_profiles_per_key), 2
        ) if max_profiles_per_key else 0.0,
        "max_velocity_profiles_per_key": max_profiles_per_key,
        "min_velocity_profiles_per_key": min_profiles_per_key,
        "velocity_profiles_per_key": velocity_profiles_per_key,
        "velocity_values_covered": velocity_values,
        "velocity_layers_covered": len(velocity_values),
        "covered_midi_range": [min(k[0] for k in keyed), max(k[0] for k in keyed)],
        "measurement_quality": {
            "median_partial_detection_ratio": float(np.median(detection_ratios)) if detection_ratios else 0.0,
            "median_decay_fit_ratio": float(np.median(decay_fit_ratios)) if decay_fit_ratios else 0.0,
            "sample_rate_range_hz": [
                min((p["sample_rate_hz"] for p in profile_quality), default=0),
                max((p["sample_rate_hz"] for p in profile_quality), default=0),
            ],
            "analysis_channel_counts": {
                channel: sum(1 for p in profile_quality if p["analysis_channel"] == channel)
                for channel in sorted({p["analysis_channel"] for p in profile_quality})
            },
            "clipped_profile_count": sum(
                1 for p in profile_quality if p["clipping_fraction"] > 1e-5
            ),
            "stereo_cancellation_profile_count": sum(
                1 for p in profile_quality if p["mid_side_cancellation_db"] < -12.0
            ),
            "profiles": profile_quality,
            "recommendations": recommendations,
        },
        "source_files": [item["file"] for _, item in sorted(keyed.items())],
        "body_mode_hz": body_modes,
        "body_mode_tau_s": body_tau,
        "reference_rms": reference_rms,
        "preset_file": output.name,
        "preset_bytes": output.stat().st_size,
        "sha256": digest,
        "contains_pcm_audio": False,
    }
    sidecar_path = output.with_suffix(output.suffix + ".json")
    with sidecar_path.open("w", encoding="utf-8") as sidecar_stream:
        json.dump(report, sidecar_stream, ensure_ascii=False, indent=2)
        sidecar_stream.write("\\n")
    return report

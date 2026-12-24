"""Manifest-driven, parameter-only measurement for large piano libraries."""
from __future__ import annotations

import hashlib
import json
import math
from pathlib import Path
from statistics import median
from typing import Any

from tools import generate_meta_piano_data as analysis

from .acoustic_features import (
    EVENT_TYPES,
    analyze_event,
    compare_microphone_captures,
)
from .cli import canonical_filename, nearest_legacy_layer, SUPPORTED
from .preset import write_preset


def load_library_manifest(root: Path, manifest_path: Path) -> dict[str, Any]:
    root = root.resolve()
    path = manifest_path if manifest_path.is_absolute() else root / manifest_path
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema_version") != 1:
        raise ValueError("library manifest must be an object with schema_version=1")

    microphones = data.get("microphones")
    recordings = data.get("recordings")
    if not isinstance(microphones, list) or not microphones:
        raise ValueError("library manifest must declare at least one microphone")
    if not isinstance(recordings, list) or not recordings:
        raise ValueError("library manifest must declare at least one recording")

    microphone_map = {}
    for microphone in microphones:
        if not isinstance(microphone, dict):
            raise ValueError("microphone entries must be objects")
        microphone_id = str(microphone.get("id", "")).strip()
        if not microphone_id or microphone_id in microphone_map:
            raise ValueError(f"empty or duplicate microphone id: {microphone_id!r}")
        for field in ("distance_m", "azimuth_deg", "elevation_deg"):
            if field in microphone:
                value = float(microphone[field])
                if not math.isfinite(value) or (field == "distance_m" and value < 0):
                    raise ValueError(f"invalid microphone {field}: {microphone_id}")
        microphone_map[microphone_id] = microphone

    reference_microphone = str(data.get("reference_microphone") or microphones[0]["id"])
    if reference_microphone not in microphone_map:
        raise ValueError("reference_microphone must match a declared microphone id")

    normalized = []
    seen_files = set()
    seen_assignments = set()
    for item in recordings:
        if not isinstance(item, dict):
            raise ValueError("recording entries must be objects")
        source_name = str(item.get("file", "")).strip()
        if not source_name:
            raise ValueError("recording is missing its file path")
        source = Path(source_name)
        resolved = (root / source).resolve() if not source.is_absolute() else source.resolve()
        try:
            relative = resolved.relative_to(root)
        except ValueError as exc:
            raise ValueError(f"recording path is outside the library folder: {source_name}") from exc
        if not resolved.is_file() or resolved.suffix.lower() not in SUPPORTED:
            raise ValueError(f"recording is missing or not WAV/AIFF: {source_name}")
        file_key = str(relative).replace("\\", "/").lower()
        if file_key in seen_files:
            raise ValueError(f"recording file assigned more than once: {source_name}")
        seen_files.add(file_key)

        kind = str(item.get("kind", "")).strip().lower()
        if kind not in ("note", "event"):
            raise ValueError(f"{source_name}: kind must be note or event")
        microphone_id = str(item.get("microphone_id", "")).strip()
        if microphone_id not in microphone_map:
            raise ValueError(f"{source_name}: unknown microphone id {microphone_id!r}")
        take_id = str(item.get("take_id", relative.stem)).strip()
        if not take_id:
            raise ValueError(f"{source_name}: take_id cannot be empty")

        record = {
            "file": str(relative).replace("\\", "/"),
            "path": resolved,
            "kind": kind,
            "microphone_id": microphone_id,
            "take_id": take_id,
        }
        if kind == "note":
            midi = int(item.get("midi", 0))
            velocity = int(item.get("velocity", 0))
            if not 21 <= midi <= 108 or not 1 <= velocity <= 127:
                raise ValueError(f"{source_name}: note MIDI or velocity is out of range")
            record.update({"midi": midi, "velocity": velocity})
            identity = (kind, microphone_id, take_id, midi, velocity)
        else:
            event_type = str(item.get("event_type", "")).strip().lower()
            if event_type not in EVENT_TYPES:
                raise ValueError(f"{source_name}: unsupported event_type {event_type!r}")
            event_midi = int(item.get("midi", 0) or 0)
            event_velocity = int(item.get("velocity", 0) or 0)
            if event_midi and not 21 <= event_midi <= 108:
                raise ValueError(f"{source_name}: event MIDI must be zero or 21-108")
            if event_velocity and not 1 <= event_velocity <= 127:
                raise ValueError(f"{source_name}: event velocity must be zero or 1-127")
            record.update({
                "event_type": event_type,
                "midi": event_midi,
                "velocity": event_velocity,
            })
            identity = (kind, microphone_id, take_id, event_type,
                        event_midi, event_velocity)
        if identity in seen_assignments:
            raise ValueError(f"duplicate recording assignment: {identity}")
        seen_assignments.add(identity)
        record["payload"] = resolved.read_bytes()
        record["sha256"] = hashlib.sha256(record["payload"]).hexdigest()
        normalized.append(record)

    return {
        "schema_version": 1,
        "reference_microphone": reference_microphone,
        "microphones": list(microphone_map.values()),
        "recordings": normalized,
    }


def _median_curve(records: list[dict[str, Any]], field: str) -> list[float]:
    values = [record[field] for record in records if field in record]
    if not values:
        return []
    width = min(len(value) for value in values)
    return [float(median(float(value[i]) for value in values))
            for i in range(width)]


def measure_library_manifest(
    input_dir: Path,
    manifest_path: Path,
    output: Path,
    preset_name: str,
    body_modes_file: Path | None = None,
) -> dict[str, Any]:
    root = input_dir.resolve()
    manifest = load_library_manifest(root, manifest_path)
    reference = manifest["reference_microphone"]
    recordings = manifest["recordings"]
    note_records = [r for r in recordings if r["kind"] == "note"]
    reference_notes = [r for r in note_records if r["microphone_id"] == reference]
    if not reference_notes:
        raise ValueError("reference microphone has no note recordings")

    measured_notes = []
    note_feature_records = []
    used_note_profiles = set()
    for record in note_records:
        midi, velocity = record["midi"], record["velocity"]
        layer = nearest_legacy_layer(velocity)
        canonical = canonical_filename(midi, layer)
        measured = analysis.analyze_wav(
            canonical, record["payload"], strict_format=False
        )
        measured.update({
            "midi": midi,
            "velocity": velocity,
            "layer": layer,
            "file": record["file"],
        })
        if record["microphone_id"] == reference:
            key = (midi, velocity)
            if key not in used_note_profiles:
                measured_notes.append(measured)
                used_note_profiles.add(key)
        partials = [p for p in measured.get("partials", []) if p is not None]
        note_feature_records.append({
            "midi": midi,
            "velocity": velocity,
            "take_id": record["take_id"],
            "microphone_id": record["microphone_id"],
            "pitch_cents": float(measured.get("pitch_cents", 0.0)),
            "inharmonicity": float(measured.get("inharmonicity", 0.0)),
            "attack_seconds": float(measured.get("attack", 0.0)),
            "decay_t20_seconds": float(measured.get("decay_t20", 0.0)),
            "partial_detection_ratio": float(measured.get("partial_detection_ratio", 0.0)),
            "partial_count": len(partials),
            "envelope": [float(v) for v in measured.get("envelope", [])],
            "contains_pcm_audio": False,
        })

    event_records = [r for r in recordings
                     if r["kind"] == "event" and r["microphone_id"] == reference]
    event_takes = []
    for record in event_records:
        model = analyze_event(record["payload"], record["event_type"])
        event_takes.append({
            "event_type": record["event_type"],
            "take_id": record["take_id"],
            "microphone_id": reference,
            "midi": int(record.get("midi", 0)),
            "velocity": int(record.get("velocity", 0)),
            "source_file": record["file"],
            **model,
        })
    variant_counts = {}
    for event in event_takes:
        identity = (event["event_type"], int(event.get("midi", 0)),
                    int(event.get("velocity", 0)))
        event["variant_index"] = variant_counts.get(identity, 0)
        variant_counts[identity] = event["variant_index"] + 1

    event_models = []
    for event_type in sorted({r["event_type"] for r in event_takes}):
        takes = [r for r in event_takes if r["event_type"] == event_type]
        event_models.append({
            "event_type": event_type,
            "take_count": len(takes),
            "envelope_times_seconds": takes[0]["envelope_times_seconds"],
            "median_envelope": _median_curve(takes, "envelope"),
            "median_band_gains": _median_curve(takes, "band_gains"),
            "median_band_decay_t20_seconds": _median_curve(
                takes, "band_decay_t20_seconds"
            ),
            "take_models": takes,
        })

    by_capture = {}
    for record in recordings:
        identity = (
            record["kind"],
            record.get("event_type"),
            record.get("midi"),
            record.get("velocity"),
            record["take_id"],
        )
        by_capture.setdefault(identity, {})[record["microphone_id"]] = record

    microphone_pairs = []
    for identity, capture_map in sorted(by_capture.items(), key=lambda item: str(item[0])):
        reference_record = capture_map.get(reference)
        if reference_record is None:
            continue
        for microphone_id, target_record in capture_map.items():
            if microphone_id == reference:
                continue
            transfer = compare_microphone_captures(
                reference_record["payload"], target_record["payload"]
            )
            kind, event_type, midi, velocity, take_id = identity
            microphone_pairs.append({
                "kind": kind,
                "event_type": event_type,
                "midi": midi,
                "velocity": velocity,
                "take_id": take_id,
                "reference_microphone": reference,
                "microphone_id": microphone_id,
                **transfer,
            })

    microphone_profiles = []
    default_band_centers = [
        float(math.sqrt(
            35.0 * (min(18000.0, 192000.0 * 0.44) / 35.0) ** (i / 24.0) *
            35.0 * (min(18000.0, 192000.0 * 0.44) / 35.0) ** ((i + 1) / 24.0)
        ))
        for i in range(24)
    ]
    for microphone in manifest["microphones"]:
        microphone_id = microphone["id"]
        pairs = [p for p in microphone_pairs if p["microphone_id"] == microphone_id]
        if microphone_id == reference:
            microphone_profiles.append({
                **microphone,
                "is_reference": True,
                "paired_capture_count": 0,
                "relative_gain_db": 0.0,
                "relative_delay_ms": 0.0,
                "band_centers_hz": default_band_centers,
                "relative_band_gain_db": [0.0] * 24,
                "correlation": 1.0,
            })
            continue
        microphone_profiles.append({
            **microphone,
            "is_reference": False,
            "paired_capture_count": len(pairs),
            "relative_gain_db": float(median([p["relative_gain_db"] for p in pairs])) if pairs else 0.0,
            "relative_delay_ms": float(median([p["relative_delay_ms"] for p in pairs])) if pairs else 0.0,
            "band_centers_hz": _median_curve(pairs, "band_centers_hz")
                if pairs else default_band_centers,
            "relative_band_gain_db": _median_curve(pairs, "relative_band_gain_db")
                if pairs else [0.0] * 24,
            "correlation": float(median([p["correlation"] for p in pairs])) if pairs else 0.0,
        })

    body_metadata = None
    if body_modes_file is not None and body_modes_file.is_file():
        body_metadata = json.loads(body_modes_file.read_text(encoding="utf-8"))
    acoustic_metadata = {
        "event_takes": event_takes,
        "microphones": microphone_profiles,
    }
    report = write_preset(
        measured_notes, output, preset_name, body_metadata, acoustic_metadata
    )
    source_hashes = {r["file"]: r["sha256"] for r in recordings}
    sidecar = {
        "format": "Fmvst parameter-only acoustic library extension",
        "schema_version": 1,
        "reference_microphone": reference,
        "microphones": microphone_profiles,
        "microphone_pair_measurements": microphone_pairs,
        "event_models": event_models,
        "note_take_variations": note_feature_records,
        "source_sha256": source_hashes,
        "contains_pcm_audio": False,
        "runtime_audio_sample_playback": False,
        "runtime_wavetable_playback": False,
    }
    sidecar_path = output.with_suffix(output.suffix + ".acoustics.json")
    sidecar_path.write_text(json.dumps(sidecar, ensure_ascii=False, indent=2),
                            encoding="utf-8")
    report["acoustic_sidecar_file"] = sidecar_path.name
    report["microphone_count"] = len(microphone_profiles)
    report["microphone_pair_measurement_count"] = len(microphone_pairs)
    report["event_type_count"] = len(event_models)
    report["event_take_count"] = len(event_takes)
    report["note_take_count"] = len(note_feature_records)
    report["contains_pcm_audio"] = False
    report["acoustic_sidecar_sha256"] = hashlib.sha256(
        sidecar_path.read_bytes()
    ).hexdigest()
    report_path = output.with_suffix(output.suffix + ".json")
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2),
                           encoding="utf-8")
    return report


def main(argv: list[str] | None = None) -> int:
    """CLI entry point for a complete multi-microphone, multi-event library."""
    import argparse

    parser = argparse.ArgumentParser(
        description="Measure a multi-velocity, multi-event, multi-microphone piano library."
    )
    parser.add_argument("--input-dir", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--name", default="Measured Piano Library")
    parser.add_argument("--body-modes", type=Path, default=None)
    args = parser.parse_args(argv)

    report = measure_library_manifest(
        args.input_dir, args.manifest, args.output, args.name, args.body_modes
    )
    print(
        f"Measured {report['key_coverage_count']} keys, "
        f"{report['source_audio_profiles']} note profiles, "
        f"{report['event_take_count']} event takes and "
        f"{report['microphone_profile_count']} microphone profiles."
    )
    print(f"Preset: {args.output} ({report['preset_bytes']} bytes)")
    print(f"SHA-256: {report['sha256']}")
    print(f"Acoustic report: {report['acoustic_sidecar_file']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

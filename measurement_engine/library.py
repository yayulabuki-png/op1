"""Manifest-driven, parameter-only measurement for large piano libraries."""
from __future__ import annotations

import hashlib
import json
import math
import copy
import time
from pathlib import Path
from statistics import median
from typing import Any

import numpy as np

from tools import generate_meta_piano_data as analysis

from .acoustic_features import (
    EVENT_TYPES,
    analyze_event,
    compare_microphone_captures,
)
from .cli import (
    SUPPORTED,
    automatic_worker_count,
    bounded_process_map,
    sha256_file,
    _measure_profile_task,
)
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
        # Keep source files on disk; do not preload a complete large library.
        record["sha256"] = sha256_file(resolved)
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




def _circular_median_angle(values: list[float]) -> float:
    vector = np.mean(np.exp(1j * np.asarray(values, dtype=np.float64)))
    return float(np.angle(vector))


def aggregate_note_takes(takes: list[dict[str, Any]]) -> dict[str, Any]:
    """Collapse same-key/velocity zone or round-robin takes into a median profile."""
    if not takes:
        raise ValueError("cannot aggregate an empty set of note takes")
    if len(takes) == 1:
        return copy.deepcopy(takes[0])

    result = copy.deepcopy(takes[0])
    scalar_fields = (
        "pitch_cents", "inharmonicity", "attack", "decay_t20", "sample_rms",
        "sustain_gain", "stereo_corr", "stereo_width_db", "partial_detection_ratio",
        "partial_detected_count", "analysis_duration_seconds", "clipping_fraction",
    )
    for field in scalar_fields:
        values = [float(item[field]) for item in takes
                  if isinstance(item.get(field), (int, float, np.number))]
        if values:
            result[field] = float(np.median(values))

    array_fields = (
        "envelope", "noise", "noise_stereo", "body_freqs", "body_residual",
        "body_residual_left", "body_residual_right",
    )
    for field in array_fields:
        arrays = [np.asarray(item[field], dtype=np.float64) for item in takes
                  if item.get(field) is not None]
        if arrays and all(array.shape == arrays[0].shape for array in arrays):
            result[field] = np.median(np.stack(arrays, axis=0), axis=0)

    partial_sets = [item.get("partials", []) for item in takes]
    if partial_sets and all(len(items) == len(partial_sets[0]) for items in partial_sets):
        merged_partials = []
        for index in range(len(partial_sets[0])):
            items = [set_[index] for set_ in partial_sets if set_[index] is not None]
            if not items:
                merged_partials.append(None)
                continue
            partial = copy.deepcopy(items[0])
            for field, value in list(partial.items()):
                values = [item.get(field) for item in items if item.get(field) is not None]
                if not values:
                    continue
                if field in ("phase", "secondary_phase") and all(
                    isinstance(x, (int, float, np.number)) for x in values
                ):
                    partial[field] = _circular_median_angle([float(x) for x in values])
                elif isinstance(value, list) and all(isinstance(x, list) for x in values):
                    arrays = [np.asarray(x, dtype=np.float64) for x in values]
                    if all(array.shape == arrays[0].shape for array in arrays):
                        partial[field] = np.median(np.stack(arrays, axis=0), axis=0).tolist()
                elif isinstance(value, (int, float, np.number)) and all(
                    isinstance(x, (int, float, np.number)) for x in values
                ):
                    partial[field] = float(np.median(np.asarray(values, dtype=np.float64)))
            merged_partials.append(partial)
        result["partials"] = merged_partials

    result["file"] = f"median-of-{len(takes)}-Kontakt-zone-takes"
    result["kontakt_zone_take_count"] = len(takes)
    return result



def measure_library_manifest(
    input_dir: Path,
    manifest_path: Path,
    output: Path,
    preset_name: str,
    body_modes_file: Path | None = None,
    workers: int = 0,
) -> dict[str, Any]:
    started = time.perf_counter()
    root = input_dir.resolve()
    manifest = load_library_manifest(root, manifest_path)
    reference = manifest["reference_microphone"]
    recordings = manifest["recordings"]
    note_records = [r for r in recordings if r["kind"] == "note"]
    reference_notes = [r for r in note_records if r["microphone_id"] == reference]
    if not reference_notes:
        raise ValueError("reference microphone has no note recordings")

    worker_count = automatic_worker_count(
        (record["path"] for record in note_records), workers
    )
    note_tasks = (
        (record["path"], record["midi"], record["velocity"], record["file"], False)
        for record in note_records
    )
    measured_note_records = bounded_process_map(
        _measure_profile_task, note_tasks, worker_count
    )
    note_profile_groups: dict[tuple[int, int], list[dict[str, Any]]] = {}
    note_feature_records = []
    for record, result in zip(note_records, measured_note_records):
        if result["error"] is not None:
            raise RuntimeError(
                f"{record['file']}: measurement failed: {result['error']}"
            )
        measured = result["measurement"]
        midi, velocity = record["midi"], record["velocity"]
        if record["microphone_id"] == reference:
            note_profile_groups.setdefault((midi, velocity), []).append(measured)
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

    measured_notes = [
        aggregate_note_takes(note_profile_groups[key])
        for key in sorted(note_profile_groups)
    ]

    event_records = [r for r in recordings
                     if r["kind"] == "event" and r["microphone_id"] == reference]
    event_takes = []
    for record in event_records:
        model = analyze_event(record["path"], record["event_type"])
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
                reference_record["path"], target_record["path"]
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
        "format": "PURE PIANO parameter-only acoustic library extension",
        "schema_version": 1,
        "reference_microphone": reference,
        "microphones": microphone_profiles,
        "microphone_pair_measurements": microphone_pairs,
        "event_models": event_models,
        "note_take_variations": note_feature_records,
        "note_profile_take_counts": {f"{key[0]}:{key[1]}": len(value) for key, value in note_profile_groups.items()},
        "source_sha256": source_hashes,
        "contains_pcm_audio": False,
        "runtime_audio_sample_playback": False,
        "runtime_wavetable_playback": False,
    }
    sidecar_path = output.with_suffix(output.suffix + ".acoustics.json")
    with sidecar_path.open("w", encoding="utf-8") as sidecar_stream:
        json.dump(sidecar, sidecar_stream, ensure_ascii=False, indent=2)
        sidecar_stream.write("\\n")
    report["acoustic_sidecar_file"] = sidecar_path.name
    report["microphone_count"] = len(microphone_profiles)
    report["microphone_pair_measurement_count"] = len(microphone_pairs)
    report["event_type_count"] = len(event_models)
    report["event_take_count"] = len(event_takes)
    report["note_take_count"] = len(note_feature_records)
    elapsed = max(time.perf_counter() - started, 1e-9)
    report["measurement_runtime"] = {
        "elapsed_seconds": round(elapsed, 4),
        "note_captures_per_second": round(len(note_records) / elapsed, 3),
        "worker_processes": worker_count,
        "parallel_strategy": "bounded-process-pool" if worker_count > 1 else "serial",
        "in_flight_task_limit": worker_count * 2,
        "source_audio_retained_in_memory": False,
        "manifest_audio_preloaded": False,
    }
    report["contains_pcm_audio"] = False
    report["acoustic_sidecar_sha256"] = sha256_file(sidecar_path)
    report_path = output.with_suffix(output.suffix + ".json")
    with report_path.open("w", encoding="utf-8") as report_stream:
        json.dump(report, report_stream, ensure_ascii=False, indent=2)
        report_stream.write("\\n")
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
    parser.add_argument("--workers", type=int, default=0,
                        help="measurement worker processes (0=automatic, 1=serial)")
    args = parser.parse_args(argv)
    if args.workers < 0:
        parser.error("--workers must be zero (automatic) or a positive integer")

    report = measure_library_manifest(
        args.input_dir, args.manifest, args.output, args.name,
        args.body_modes, workers=args.workers,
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

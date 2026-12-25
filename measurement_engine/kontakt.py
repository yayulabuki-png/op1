"""Kontakt KSP zone-map importer for PURE PIANO.

Kontakt exports zone metadata to an NKA string array. This module never opens
NKI/NKM/NKB/NKX/NCW containers and never bypasses library protection. Only
WAV/AIFF audio already accessible to the user is analyzed.
"""
from __future__ import annotations

import csv
import hashlib
import json
import math
import tempfile
import time
from collections import OrderedDict
from fractions import Fraction
from pathlib import Path
from typing import Any

import numpy as np
import soundfile as sf

from . import LOSSLESS_AUDIO_SUBTYPES
from .cli import SUPPORTED, sha256_file

MAP_MAGIC = ("PURE_PIANO_KONTAKT_MAP", "1")
ZONE_FIELDS = 22


def _integer(value: str, label: str) -> int:
    try:
        return int(float(value.strip()))
    except (TypeError, ValueError) as exc:
        raise ValueError(f"Kontakt map has an invalid {label}: {value!r}") from exc


def parse_kontakt_nka(path: Path) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """Read the KSP string-array NKA produced by the PURE PIANO exporter."""
    text = path.read_text(encoding="utf-8-sig")
    rows = [next(csv.reader([line], delimiter="|")) for line in text.splitlines() if line.strip()]
    marker_index = next(
        (i for i, row in enumerate(rows) if tuple(row[:2]) == MAP_MAGIC), None
    )
    if marker_index is None:
        raise ValueError(
            "This is not a PURE PIANO Kontakt zone map. Re-export it with "
            "kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp."
        )

    zones: dict[int, dict[str, Any]] = {}
    loops: list[dict[str, Any]] = []
    for row_number, row in enumerate(rows[marker_index + 1 :], start=marker_index + 2):
        kind = row[0].strip().upper()
        if kind == "ZONE":
            if len(row) != ZONE_FIELDS:
                raise ValueError(
                    f"Kontakt map row {row_number}: expected {ZONE_FIELDS} ZONE fields, got {len(row)}."
                )
            sample_extension = row[4].strip().lower()
            if sample_extension and not sample_extension.startswith("."):
                sample_extension = "." + sample_extension
            zone = {
                "zone_index": _integer(row[1], "zone index"),
                "zone_id": _integer(row[2], "zone id"),
                "sample_path": row[3].strip(),
                "sample_extension": sample_extension,
                "low_key": _integer(row[5], "low key"),
                "high_key": _integer(row[6], "high key"),
                "root_key": _integer(row[7], "root key"),
                "low_velocity": _integer(row[8], "low velocity"),
                "high_velocity": _integer(row[9], "high velocity"),
                "fade_low_key": _integer(row[10], "low-key fade"),
                "fade_high_key": _integer(row[11], "high-key fade"),
                "fade_low_velocity": _integer(row[12], "low-velocity fade"),
                "fade_high_velocity": _integer(row[13], "high-velocity fade"),
                "tune_raw": _integer(row[14], "zone tune"),
                "volume_raw": _integer(row[15], "zone volume"),
                "pan_raw": _integer(row[16], "zone pan"),
                "group_index": _integer(row[17], "group index"),
                "sample_start": _integer(row[18], "sample start"),
                "sample_end": _integer(row[19], "sample end"),
                "sample_mod_range": _integer(row[20], "sample start modulation range"),
                "sample_rate": _integer(row[21], "sample rate"),
                "loops": [],
            }
            if zone["zone_id"] in zones:
                raise ValueError(f"Duplicate Kontakt zone ID: {zone['zone_id']}")
            if not zone["sample_path"]:
                continue
            if not (0 <= zone["low_key"] <= zone["high_key"] <= 127):
                raise ValueError(f"Zone {zone['zone_id']}: invalid key range.")
            if not (0 <= zone["root_key"] <= 127):
                raise ValueError(f"Zone {zone['zone_id']}: invalid root key.")
            if not (1 <= zone["low_velocity"] <= zone["high_velocity"] <= 127):
                raise ValueError(f"Zone {zone['zone_id']}: invalid velocity range.")
            zones[zone["zone_id"]] = zone
        elif kind == "LOOP":
            if len(row) != 9:
                raise ValueError(
                    f"Kontakt map row {row_number}: expected 9 LOOP fields, got {len(row)}."
                )
            loops.append({
                "zone_id": _integer(row[1], "loop zone id"),
                "loop_index": _integer(row[2], "loop index"),
                "mode": _integer(row[3], "loop mode"),
                "start": _integer(row[4], "loop start"),
                "length": _integer(row[5], "loop length"),
                "crossfade": _integer(row[6], "loop crossfade"),
                "count": _integer(row[7], "loop count"),
                "tuning": _integer(row[8], "loop tuning"),
            })
        else:
            raise ValueError(f"Kontakt map row {row_number}: unknown record type {kind!r}.")

    for loop in loops:
        zone = zones.get(loop["zone_id"])
        if zone is not None:
            zone["loops"].append(loop)
    if not zones:
        raise ValueError("Kontakt map contains no zones with assigned samples.")
    return list(zones.values()), loops


def expand_kontakt_zones(
    zones: list[dict[str, Any]], low_key: int = 21, high_key: int = 108
) -> list[tuple[dict[str, Any], int, int]]:
    """Expand Kontakt key ranges into one midpoint-velocity anchor per zone."""
    expanded: list[tuple[dict[str, Any], int, int]] = []
    for zone in zones:
        first = max(low_key, zone["low_key"])
        last = min(high_key, zone["high_key"])
        if first > last:
            continue
        velocity = max(1, min(127, (zone["low_velocity"] + zone["high_velocity"]) // 2))
        for midi in range(first, last + 1):
            expanded.append((zone, midi, velocity))
    if not expanded:
        raise ValueError(
            "Kontakt zone map does not overlap PURE PIANO's supported MIDI range 21–108."
        )
    return expanded


def _resolve_sample(root: Path, zone: dict[str, Any]) -> Path:
    raw = zone["sample_path"].replace("\\", "/")
    candidate = Path(raw)
    suffix = candidate.suffix.lower()

    if candidate.is_absolute() and candidate.is_file() and suffix in SUPPORTED:
        resolved = candidate.resolve()
        try:
            resolved.relative_to(root.resolve())
        except ValueError as exc:
            raise ValueError(
                f"Zone {zone['zone_id']}: sample is outside the selected folder. "
                "Choose a folder containing the authorized exported WAV/AIFF files."
            ) from exc
        return resolved

    relative_candidate = (root / candidate).resolve()
    if relative_candidate.is_file() and relative_candidate.suffix.lower() in SUPPORTED:
        return relative_candidate

    # Kontakt batch conversion can replace an NCW asset with WAV/AIF while
    # retaining its basename. Accept a unique exported audio file with that stem.
    stem = candidate.stem.casefold()
    matches = [
        item.resolve() for item in root.rglob("*")
        if item.is_file() and item.suffix.lower() in SUPPORTED
        and item.stem.casefold() == stem
    ]
    if len(matches) == 1:
        return matches[0]
    if len(matches) > 1:
        raise ValueError(
            f"Zone {zone['zone_id']}: multiple exported audio files match {candidate.name}. "
            "Keep unique sample names or update the Kontakt map path."
        )

    if suffix == ".ncw" or zone["sample_extension"] == ".ncw":
        raise ValueError(
            f"Zone {zone['zone_id']} references Kontakt NCW audio ({candidate.name}), "
            "which PURE PIANO does not decode. In Kontakt, use the supported "
            "Collect Samples / Batch Compress export to WAV/AIF when permitted, "
            "or render the note through Kontakt to WAV/AIFF. Do not bypass protection."
        )
    raise ValueError(
        f"Zone {zone['zone_id']}: exported audio not found for {candidate}. "
        "Select the folder containing its authorized WAV/AIFF export."
    )



class _DecodedSampleCache:
    """Small LRU of decoded source samples; never caches per-note resampled copies."""
    def __init__(self, max_bytes: int = 256 * 1024 * 1024):
        self.max_bytes = max_bytes
        self.current_bytes = 0
        self.entries: OrderedDict[Path, tuple[np.ndarray, int, str]] = OrderedDict()
        self.hits = 0
        self.misses = 0
        self.evictions = 0

    def get(self, path: Path) -> tuple[np.ndarray, int, str]:
        key = path.resolve()
        cached = self.entries.get(key)
        if cached is not None:
            self.entries.move_to_end(key)
            self.hits += 1
            return cached

        self.misses += 1
        info = sf.info(str(key))
        if info.subtype not in LOSSLESS_AUDIO_SUBTYPES:
            raise ValueError(
                f"Kontakt sample {key.name} uses {info.subtype}; "
                "linear PCM or IEEE float is required for precision analysis."
            )
        audio, sample_rate = sf.read(
            str(key), dtype="float64", always_2d=True
        )
        if audio.size == 0 or not np.isfinite(audio).all():
            raise ValueError(f"Kontakt sample is empty or contains non-finite audio: {key.name}")
        if sample_rate < 22050 or sample_rate > 192000:
            raise ValueError(
                f"Kontakt sample rate {sample_rate} is outside 22050–192000 Hz: {key.name}"
            )
        audio = np.asarray(audio, dtype=np.float64)
        digest = sha256_file(key)
        entry = (audio, int(sample_rate), digest)

        # A single oversized sample is retained alone so a multi-key zone still
        # decodes/hashes its source only once. Otherwise enforce the byte budget.
        while self.entries and self.current_bytes + audio.nbytes > self.max_bytes:
            _, removed = self.entries.popitem(last=False)
            self.current_bytes -= removed[0].nbytes
            self.evictions += 1
        self.entries[key] = entry
        self.current_bytes += audio.nbytes
        return entry



def _apply_zone_playback(
    source: Path,
    destination: Path,
    zone: dict[str, Any],
    target_key: int,
    decoded_sample: tuple[np.ndarray, int, str] | None = None,
) -> dict[str, Any]:
    """Apply static zone pitch, gain, and pan to a temporary analysis copy."""
    try:
        from scipy.signal import resample_poly
    except ImportError as exc:
        raise RuntimeError(
            "Kontakt zone pitch mapping requires SciPy. Install the measurement "
            "requirements with: python -m pip install -r requirements-measurement.txt"
        ) from exc

    if decoded_sample is None:
        base_audio, sample_rate = sf.read(
            str(source), dtype="float64", always_2d=True
        )
        source_digest = sha256_file(source)
    else:
        base_audio, sample_rate, source_digest = decoded_sample
    audio = np.array(base_audio, dtype=np.float64, copy=True)
    if audio.size == 0 or not np.isfinite(audio).all():
        raise ValueError(f"Zone {zone['zone_id']}: source audio is empty or non-finite.")
    if sample_rate < 22050 or sample_rate > 192000:
        raise ValueError(
            f"Zone {zone['zone_id']}: sample rate {sample_rate} is outside 22050–192000 Hz."
        )

    # KSP $ZONE_PAR_TUNE is measured in cents; the parameter range is ±3600.
    tune_cents = float(zone["tune_raw"])
    semitones = (target_key - zone["root_key"]) + tune_cents / 100.0
    ratio = 2.0 ** (semitones / 12.0)
    if not math.isfinite(ratio) or ratio <= 0.0:
        raise ValueError(f"Zone {zone['zone_id']}: invalid pitch ratio.")
    if abs(semitones) > 1e-6:
        fraction = Fraction(ratio).limit_denominator(8192)
        audio = resample_poly(
            audio, up=fraction.denominator, down=fraction.numerator, axis=0
        )

    # KSP zone volume is stored in 0.01 dB units and pan in 0.1-percent units.
    volume_db = float(zone["volume_raw"]) / 100.0
    audio *= 10.0 ** (volume_db / 20.0)
    pan = max(-100.0, min(100.0, float(zone["pan_raw"]) / 10.0)) / 100.0
    if audio.shape[1] == 1:
        angle = (pan + 1.0) * math.pi / 4.0
        audio = np.column_stack((audio[:, 0] * math.cos(angle),
                                 audio[:, 0] * math.sin(angle)))
    elif pan < 0.0:
        audio[:, 1] *= math.cos(abs(pan) * math.pi / 2.0)
    elif pan > 0.0:
        audio[:, 0] *= math.cos(pan * math.pi / 2.0)

    destination.parent.mkdir(parents=True, exist_ok=True)
    sf.write(str(destination), audio, sample_rate, format="WAV", subtype="FLOAT")
    return {
        "source_file": source.name,
        "source_sha256": source_digest,
        "source_sample_rate_hz": int(sample_rate),
        "target_midi": int(target_key),
        "pitch_shift_semitones": float(semitones),
        "pitch_ratio": float(ratio),
        "zone_volume_db": float(volume_db),
        "zone_pan_percent": float(pan * 100.0),
        "analysis_file": destination.name,
    }


def measure_kontakt_zone_map(
    input_dir: Path,
    map_file: Path,
    output: Path,
    preset_name: str,
    body_modes_file: Path | None = None,
    workers: int = 0,
) -> dict[str, Any]:
    from .library import measure_library_manifest

    started = time.perf_counter()
    root = input_dir.resolve()
    zones, loops = parse_kontakt_nka(map_file)
    expanded = expand_kontakt_zones(zones)
    sample_paths = {
        zone["zone_id"]: _resolve_sample(root, zone)
        for zone in zones
        if any(item[0]["zone_id"] == zone["zone_id"] for item in expanded)
    }

    with tempfile.TemporaryDirectory(prefix="pure-piano-kontakt-") as temporary:
        work = Path(temporary)
        audio_dir = work / "audio"
        audio_dir.mkdir(parents=True, exist_ok=True)
        recordings = []
        expanded_metadata = []
        source_hashes: dict[str, str] = {}
        sample_cache = _DecodedSampleCache()
        for zone, midi, velocity in expanded:
            source = sample_paths[zone["zone_id"]]
            decoded_sample = sample_cache.get(source)
            filename = (
                f"zone-{zone['zone_index']:05d}-id-{zone['zone_id']}-"
                f"midi-{midi:03d}-velocity-{velocity:03d}.wav"
            )
            destination = audio_dir / filename
            transformed = _apply_zone_playback(
                source, destination, zone, midi, decoded_sample
            )
            source_hashes[str(source.relative_to(root)).replace("\\", "/")] = (
                transformed["source_sha256"]
            )
            take_id = f"kontakt-zone-{zone['zone_index']}-{zone['zone_id']}"
            recordings.append({
                "file": filename,
                "kind": "note",
                "midi": midi,
                "velocity": velocity,
                "microphone_id": "kontakt-reference",
                "take_id": take_id,
            })
            expanded_metadata.append({
                "zone_index": zone["zone_index"],
                "zone_id": zone["zone_id"],
                "group_index": zone["group_index"],
                "key_range": [zone["low_key"], zone["high_key"]],
                "velocity_range": [zone["low_velocity"], zone["high_velocity"]],
                "velocity_anchor": velocity,
                "root_key": zone["root_key"],
                "fade_key": [zone["fade_low_key"], zone["fade_high_key"]],
                "fade_velocity": [zone["fade_low_velocity"], zone["fade_high_velocity"]],
                "sample_start": zone["sample_start"],
                "sample_end": zone["sample_end"],
                "sample_start_mod_range": zone["sample_mod_range"],
                "sample_rate_from_zone_hz": zone["sample_rate"],
                "loops": zone["loops"],
                **transformed,
            })

        manifest_path = work / "kontakt-library.json"
        manifest_path.write_text(json.dumps({
            "schema_version": 1,
            "reference_microphone": "kontakt-reference",
            "microphones": [{
                "id": "kontakt-reference",
                "type": "Kontakt zone render",
                "model": "KSP-exported zone map",
                "directivity": "unknown",
            }],
            "recordings": recordings,
        }, ensure_ascii=False, indent=2), encoding="utf-8")

        report = measure_library_manifest(
            audio_dir, manifest_path, output, preset_name, body_modes_file,
            workers=workers,
        )

    interpretation = (
        "Each Kontakt zone is measured for every key in its key range. Its "
        "velocity zone is represented by the integer midpoint. Overlapping "
        "zones, including round-robin alternatives, are measured as separate "
        "takes and median-aggregated into one key/velocity parameter profile. "
        "The current PURE PIANO renderer does not replay Kontakt round-robin "
        "selection, zone crossfade curves, sample-start modulation, or sample "
        "loops; these settings are preserved as audit metadata."
    )
    sidecar_path = output.with_suffix(output.suffix + ".acoustics.json")
    sidecar = json.loads(sidecar_path.read_text(encoding="utf-8"))
    kontakt_metadata = {
        "format": "PURE PIANO Kontakt zone measurement",
        "map_file": map_file.name,
        "zone_count": len(zones),
        "active_loop_record_count": len(loops),
        "expanded_zone_key_velocity_take_count": len(expanded),
        "unique_key_velocity_profile_count": len({
            (midi, velocity) for _, midi, velocity in expanded
        }),
        "source_sample_sha256": source_hashes,
        "zone_metadata": expanded_metadata,
        "runtime_limitations": [
            "Kontakt round-robin playback is not reproduced; zone takes are median-aggregated.",
            "Kontakt key/velocity crossfade curves are recorded but not synthesized.",
            "Kontakt loops and sample-start modulation are recorded but are not playback instructions for PURE PIANO.",
        ],
        "interpretation": interpretation,
        "contains_pcm_audio": False,
    }
    sidecar["kontakt_zone_measurement"] = kontakt_metadata
    sidecar_path.write_text(json.dumps(sidecar, ensure_ascii=False, indent=2),
                            encoding="utf-8")
    report["kontakt_zone_measurement"] = {
        key: value for key, value in kontakt_metadata.items()
        if key != "zone_metadata"
    }
    report["kontakt_zone_measurement"]["zone_metadata_record_count"] = len(expanded_metadata)
    report["kontakt_zone_measurement"]["zone_metadata"] = expanded_metadata
    report["kontakt_runtime_scope"] = interpretation
    report["kontakt_measurement_performance"] = {
        "elapsed_seconds": round(max(time.perf_counter() - started, 1e-9), 4),
        "zone_key_velocity_takes": len(expanded),
        "source_decode_cache_hits": sample_cache.hits,
        "source_decode_cache_misses": sample_cache.misses,
        "source_decode_cache_evictions": sample_cache.evictions,
        "source_decode_cache_bytes": sample_cache.current_bytes,
        "source_audio_decode_reused": True,
    }
    report["acoustic_sidecar_sha256"] = hashlib.sha256(sidecar_path.read_bytes()).hexdigest()
    report_path = output.with_suffix(output.suffix + ".json")
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2),
                           encoding="utf-8")
    return report

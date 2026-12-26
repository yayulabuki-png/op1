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
import struct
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

# The standard folder analyser can decode a conservative NCW subset. The
# Kontakt zone-map transformer still needs libsndfile-readable audio because
# it pitch-rate converts source PCM and writes a playback bank.
KONTAKT_AUDIO_SUPPORTED = SUPPORTED - {".ncw"}
KONTAKT_CACHE_BYTES = 256 * 1024 * 1024
KONTAKT_MAX_SOURCE_DECODED_BYTES = 128 * 1024 * 1024
KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES = 256 * 1024 * 1024
KONTAKT_MAX_TEMPORARY_AUDIO_BYTES = 4 * 1024 ** 3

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
    round_robin_groups: dict[int, int] = {}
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
                "round_robin_class": 0,
                "round_robin_position": 0,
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
        elif kind == "GROUP":
            if len(row) != 3:
                raise ValueError(
                    f"Kontakt map row {row_number}: expected 3 GROUP fields, got {len(row)}."
                )
            group_index = _integer(row[1], "group index")
            cycle_class = _integer(row[2], "round-robin cycle class")
            if group_index < 0 or cycle_class < 0:
                raise ValueError(f"Kontakt map row {row_number}: invalid round-robin group.")
            if group_index in round_robin_groups:
                raise ValueError(f"Duplicate Kontakt group metadata: {group_index}")
            round_robin_groups[group_index] = cycle_class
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

    playable_group_indices = {
        zone["group_index"] for zone in zones.values()
        if zone["low_key"] <= 108 and zone["high_key"] >= 21
    }
    groups_by_class: dict[int, list[int]] = {}
    for group_index, cycle_class in round_robin_groups.items():
        if group_index in playable_group_indices:
            groups_by_class.setdefault(cycle_class, []).append(group_index)
    group_round_robin_position = {}
    for cycle_class, group_indices in groups_by_class.items():
        for position, group_index in enumerate(sorted(group_indices), start=1):
            group_round_robin_position[group_index] = (cycle_class + 1, position)
    for zone in zones.values():
        round_robin = group_round_robin_position.get(zone["group_index"])
        if round_robin is not None:
            zone["round_robin_class"], zone["round_robin_position"] = round_robin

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

    if candidate.is_absolute() and candidate.is_file() and suffix in KONTAKT_AUDIO_SUPPORTED:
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
    try:
        relative_candidate.relative_to(root.resolve())
    except ValueError as exc:
        raise ValueError(
            f"Zone {zone['zone_id']}: sample path escapes the selected folder. "
            "Choose a folder containing the authorized exported audio files."
        ) from exc
    if relative_candidate.is_file() and relative_candidate.suffix.lower() in KONTAKT_AUDIO_SUPPORTED:
        return relative_candidate

    # Kontakt batch conversion can replace an NCW asset with WAV/AIF while
    # retaining its basename. Accept a unique exported audio file with that stem.
    stem = candidate.stem.casefold()
    root_resolved = root.resolve()
    matches = []
    for item in root.rglob("*"):
        if not item.is_file() or item.suffix.lower() not in KONTAKT_AUDIO_SUPPORTED:
            continue
        if item.stem.casefold() != stem:
            continue
        resolved = item.resolve()
        try:
            resolved.relative_to(root_resolved)
        except ValueError:
            # Do not follow a sample-file symlink outside the selected folder.
            continue
        matches.append(resolved)
    if len(matches) == 1:
        return matches[0]
    if len(matches) > 1:
        raise ValueError(
            f"Zone {zone['zone_id']}: multiple exported audio files match {candidate.name}. "
            "Keep unique sample names or update the Kontakt map path."
        )

    if suffix == ".ncw" or zone["sample_extension"] == ".ncw":
        raise ValueError(
            f"Zone {zone['zone_id']} references NCW audio ({candidate.name}). "
            "The standalone folder analyser supports only a conservative NCW subset, "
            "but Kontakt zone mapping requires a WAV/AIFF/FLAC/CAF/AU source for "
            "pitch-rate conversion and playback-bank generation. Place an authorized "
            "same-basename WAV/AIF export in the selected folder, or use the ordinary "
            "NCW folder-measurement mode without a Kontakt map. Do not bypass protection."
        )
    raise ValueError(
        f"Zone {zone['zone_id']}: exported audio not found for {candidate}. "
        "Select the folder containing its authorized WAV/AIFF export."
    )



class _DecodedSampleCache:
    """LRU of decoded samples with hard per-source and total RAM limits."""
    def __init__(self, max_bytes: int = KONTAKT_CACHE_BYTES):
        if max_bytes < 0:
            raise ValueError("Kontakt sample cache size cannot be negative")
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
        if info.channels not in (1, 2) or info.frames <= 0:
            raise ValueError(
                f"Kontakt sample {key.name} must be non-empty mono/stereo audio."
            )
        if not 22050 <= info.samplerate <= 192000:
            raise ValueError(
                f"Kontakt sample rate {info.samplerate} is outside 22050–192000 Hz: {key.name}"
            )
        decoded_bytes = int(info.frames) * int(info.channels) * np.dtype(np.float64).itemsize
        if decoded_bytes > KONTAKT_MAX_SOURCE_DECODED_BYTES:
            raise ValueError(
                f"Kontakt sample {key.name} decodes to {decoded_bytes} bytes, "
                f"exceeding the {KONTAKT_MAX_SOURCE_DECODED_BYTES}-byte in-memory "
                "zone-transform limit. Use a shorter authorized export or the ordinary "
                "file-backed folder analyser."
            )
        audio, sample_rate = sf.read(
            str(key), dtype="float64", always_2d=True
        )
        if (
            audio.size == 0
            or not np.isfinite(audio).all()
            or audio.shape != (int(info.frames), int(info.channels))
            or int(sample_rate) != int(info.samplerate)
        ):
            raise ValueError(
                f"Kontakt sample is empty, changed during inspection, or contains "
                f"non-finite audio: {key.name}"
            )
        audio = np.asarray(audio, dtype=np.float64)
        digest = sha256_file(key)
        entry = (audio, int(sample_rate), digest)

        # Never retain an entry larger than the configured cache budget. It is
        # returned to the caller for this zone and released after transformation.
        if audio.nbytes <= self.max_bytes:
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
    """Apply static zone pitch, gain, and pan to a size-bounded analysis copy."""
    try:
        from scipy.signal import resample_poly
    except ImportError as exc:
        raise RuntimeError(
            "Kontakt zone pitch mapping requires SciPy. Install the measurement "
            "requirements with: python -m pip install -r requirements-measurement.txt"
        ) from exc

    if decoded_sample is None:
        info = sf.info(str(source))
        if info.subtype not in LOSSLESS_AUDIO_SUBTYPES:
            raise ValueError(
                f"Kontakt sample {source.name} uses {info.subtype}; "
                "linear PCM or IEEE float is required."
            )
        if info.channels not in (1, 2) or info.frames <= 0:
            raise ValueError(f"Kontakt sample {source.name} must be non-empty mono/stereo audio.")
        if not 22050 <= info.samplerate <= 192000:
            raise ValueError(f"Kontakt sample rate {info.samplerate} is outside 22050–192000 Hz.")
        source_decoded_bytes = int(info.frames) * int(info.channels) * 8
        if source_decoded_bytes > KONTAKT_MAX_SOURCE_DECODED_BYTES:
            raise ValueError(
                f"Kontakt sample {source.name} exceeds the "
                f"{KONTAKT_MAX_SOURCE_DECODED_BYTES}-byte in-memory zone-transform limit."
            )
        base_audio, sample_rate = sf.read(
            str(source), dtype="float64", always_2d=True
        )
        if (
            base_audio.shape != (int(info.frames), int(info.channels))
            or int(sample_rate) != int(info.samplerate)
        ):
            raise ValueError(
                f"Kontakt sample {source.name} changed between inspection and decode."
            )
        source_digest = sha256_file(source)
    else:
        base_audio, sample_rate, source_digest = decoded_sample

    if base_audio.ndim != 2 or base_audio.shape[1] not in (1, 2):
        raise ValueError(f"Zone {zone['zone_id']}: source audio must be mono or stereo.")
    if base_audio.nbytes > KONTAKT_MAX_SOURCE_DECODED_BYTES:
        raise ValueError(
            f"Zone {zone['zone_id']}: decoded source exceeds the "
            f"{KONTAKT_MAX_SOURCE_DECODED_BYTES}-byte in-memory transformation limit."
        )
    if base_audio.size == 0 or not np.isfinite(base_audio).all():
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
    fraction = Fraction(ratio).limit_denominator(8192)
    output_frames = int(base_audio.shape[0])
    if abs(semitones) > 1e-6:
        output_frames = (
            output_frames * fraction.denominator + fraction.numerator - 1
        ) // fraction.numerator

    pan = max(-100.0, min(100.0, float(zone["pan_raw"]) / 10.0)) / 100.0
    output_channels = 2  # All transformed WAV analysis assets are stereo.
    output_bytes = output_frames * output_channels * np.dtype(np.float64).itemsize
    if output_bytes > KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES:
        raise ValueError(
            f"Zone {zone['zone_id']}: pitch-transformed audio would require "
            f"{output_bytes} bytes, exceeding the "
            f"{KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES}-byte in-memory transformation limit."
        )

    audio = np.array(base_audio, dtype=np.float64, copy=True)
    if abs(semitones) > 1e-6:
        audio = resample_poly(
            audio, up=fraction.denominator, down=fraction.numerator, axis=0
        )
    if audio.nbytes > KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES:
        raise ValueError(
            f"Zone {zone['zone_id']}: transformed audio exceeds the "
            f"{KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES}-byte in-memory transformation limit."
        )

    # KSP zone volume is stored in 0.01 dB units and pan in 0.1-percent units.
    volume_db = float(zone["volume_raw"]) / 100.0
    audio *= 10.0 ** (volume_db / 20.0)
    if audio.shape[1] == 1:
        angle = (pan + 1.0) * math.pi / 4.0
        audio = np.column_stack((audio[:, 0] * math.cos(angle),
                                 audio[:, 0] * math.sin(angle)))
    elif pan < 0.0:
        audio[:, 1] *= math.cos(abs(pan) * math.pi / 2.0)
    elif pan > 0.0:
        audio[:, 0] *= math.cos(pan * math.pi / 2.0)

    if audio.nbytes > KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES:
        raise ValueError(
            f"Zone {zone['zone_id']}: channel conversion exceeds the "
            f"{KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES}-byte in-memory transformation limit."
        )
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


def write_kontakt_playback_bank(
    root: Path,
    zones: list[dict[str, Any]],
    sample_paths: dict[int, Path],
    output: Path,
) -> dict[str, Any]:
    """Write authorized Kontakt WAV/AIFF assets and Zone playback data.

    This is a separate PCM asset package. The .fmpreset remains parameter-only.
    """
    root = root.resolve()
    unique_samples: list[Path] = []
    sample_indices: dict[Path, int] = {}
    for zone in zones:
        source = sample_paths.get(zone["zone_id"])
        if source is None:
            continue
        source = source.resolve()
        try:
            source.relative_to(root)
        except ValueError as exc:
            raise ValueError(
                f"Kontakt playback sample {source} is outside the selected folder."
            ) from exc
        if not source.is_file():
            raise ValueError(f"Kontakt playback sample is missing: {source}")
        if source not in sample_indices:
            sample_indices[source] = len(unique_samples)
            unique_samples.append(source)
    if not unique_samples:
        raise ValueError("Kontakt playback bank has no source samples.")

    sample_metadata = []
    total_frames = 0
    total_pcm_bytes = 0
    for source in unique_samples:
        info = sf.info(str(source))
        if info.subtype not in LOSSLESS_AUDIO_SUBTYPES:
            raise ValueError(
                f"Kontakt playback source {source.name} uses {info.subtype}; "
                "linear PCM or IEEE float is required."
            )
        if not 22050 <= info.samplerate <= 192000 or info.channels not in (1, 2):
            raise ValueError(
                f"Kontakt playback source {source.name} must be mono/stereo at "
                "22050–192000 Hz."
            )
        if info.frames <= 0 or info.frames > 100_000_000:
            raise ValueError(f"Kontakt playback source {source.name} has an invalid frame count.")
        total_frames += int(info.frames)
        total_pcm_bytes += int(info.frames) * int(info.channels) * 4
        if total_frames > 200_000_000 or total_pcm_bytes > 900 * 1024 * 1024:
            raise ValueError(
                "Kontakt playback package exceeds the 200-million-frame / 900 MiB PCM limit."
            )
        sample_metadata.append({
            "path": source,
            "sample_rate": int(info.samplerate),
            "channels": int(info.channels),
            "frames": int(info.frames),
            "subtype": str(info.subtype),
        })

    bank_path = Path(output).with_suffix(".kontaktbank")
    bank_path.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    bytes_written = 0

    def write_bytes(stream, data: bytes):
        nonlocal bytes_written
        if bytes_written + len(data) > 1024 * 1024 * 1024:
            raise ValueError("Kontakt playback bank exceeds the 1 GiB package limit.")
        stream.write(data)
        digest.update(data)
        bytes_written += len(data)

    def write_u32(stream, value: int):
        value = int(value)
        if value < 0 or value > 0xFFFFFFFF:
            raise ValueError(f"Kontakt playback integer is outside uint32 range: {value}")
        write_bytes(stream, struct.pack("<I", value))

    def write_f32(stream, value: float):
        value = float(value)
        if not math.isfinite(value):
            raise ValueError("Kontakt playback metadata contains a non-finite float.")
        write_bytes(stream, struct.pack("<f", value))

    bank_created = False
    try:
        bank_stream = bank_path.open("xb")
        bank_created = True
        with bank_stream as stream:
            write_bytes(stream, b"PPKTBK1\0")
            write_u32(stream, 1)
            write_u32(stream, len(unique_samples))
            write_u32(stream, len(zones))

            for zone in zones:
                sample_index = sample_indices.get(
                    sample_paths[zone["zone_id"]].resolve()
                )
                if sample_index is None:
                    raise ValueError(
                        f"Kontakt zone {zone['zone_id']} has no playback sample mapping."
                    )
                fields = [
                    zone["zone_id"], sample_index, zone["group_index"],
                    zone.get("round_robin_class", 0),
                    zone.get("round_robin_position", 0),
                    zone["low_key"], zone["high_key"], zone["root_key"],
                    zone["low_velocity"], zone["high_velocity"],
                    zone["fade_low_key"], zone["fade_high_key"],
                    zone["fade_low_velocity"], zone["fade_high_velocity"],
                    zone["sample_start"], zone["sample_end"],
                    zone["sample_mod_range"], zone["sample_rate"],
                ]
                for value in fields:
                    write_u32(stream, value)
                write_f32(stream, float(zone["tune_raw"]))
                write_f32(stream, float(zone["volume_raw"]) / 100.0)
                write_f32(stream, float(zone["pan_raw"]) / 10.0)
                loops = zone.get("loops", [])[:8]
                write_u32(stream, len(loops))
                for loop in loops:
                    for value in (
                        loop["mode"], loop["start"], loop["length"],
                        loop["crossfade"], loop["count"],
                    ):
                        write_u32(stream, value)
                    write_f32(stream, float(loop["tuning"]))

            for sample in sample_metadata:
                write_u32(stream, sample["sample_rate"])
                write_u32(stream, sample["channels"])
                write_u32(stream, sample["frames"])
                with sf.SoundFile(str(sample["path"]), mode="r") as audio:
                    remaining = sample["frames"]
                    while remaining > 0:
                        block = audio.read(
                            min(262144, remaining),
                            dtype="float32",
                            always_2d=True,
                        )
                        if block.size == 0 or not np.isfinite(block).all():
                            raise ValueError(
                                f"Kontakt playback source {sample['path'].name} "
                                "ended early or contains non-finite PCM."
                            )
                        block = np.asarray(block, dtype="<f4", order="C")
                        write_bytes(stream, block.tobytes(order="C"))
                        remaining -= int(block.shape[0])
            stream.flush()
    except Exception:
        if bank_created:
            try:
                bank_path.unlink(missing_ok=True)
            except OSError:
                pass
        raise

    return {
        "file": bank_path.name,
        "sha256": digest.hexdigest(),
        "bytes": bytes_written,
        "zone_count": len(zones),
        "unique_source_sample_count": len(unique_samples),
        "sample_frame_count": total_frames,
        "sample_rate_range_hz": [
            min(item["sample_rate"] for item in sample_metadata),
            max(item["sample_rate"] for item in sample_metadata),
        ],
        "source_samples": [item["path"].name for item in sample_metadata],
        "contains_pcm_audio": True,
        "playback_controls": {
            "round_robin": "Kontakt group Cycle Round Robin classes; positions derived from group order",
            "sample_start_modulation": "normalized CC1 mapped across exported sample-start modulation range",
            "loop_modes": [1, 2, 3, 4],
            "loop_crossfade_unit": "microseconds",
            "zone_key_velocity_fades": "equal-power sine law",
        },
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
        temporary_audio_bytes = 0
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
            temporary_audio_bytes += destination.stat().st_size
            if temporary_audio_bytes > KONTAKT_MAX_TEMPORARY_AUDIO_BYTES:
                raise ValueError(
                    "Kontakt zone analysis temporary WAV assets exceed the "
                    f"{KONTAKT_MAX_TEMPORARY_AUDIO_BYTES}-byte total disk limit."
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
                "round_robin_class": zone.get("round_robin_class", 0),
                "round_robin_position": zone.get("round_robin_position", 0),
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
        with manifest_path.open("w", encoding="utf-8") as manifest_stream:
            json.dump({
                "schema_version": 1,
                "reference_microphone": "kontakt-reference",
                "microphones": [{
                    "id": "kontakt-reference",
                    "type": "Kontakt zone render",
                    "model": "KSP-exported zone map",
                    "directivity": "unknown",
                }],
                "recordings": recordings,
            }, manifest_stream, ensure_ascii=False, indent=2)
            manifest_stream.write("\n")

        report = measure_library_manifest(
            audio_dir, manifest_path, output, preset_name, body_modes_file,
            workers=workers,
        )

    playback_zones = [
        zone for zone in zones if zone["zone_id"] in sample_paths
    ]
    playback_bank_report = write_kontakt_playback_bank(
        root, playback_zones, sample_paths, output
    )

    interpretation = (
        "Each Kontakt zone is measured for every key in its key range. Its "
        "velocity zone is represented by the integer midpoint. Overlapping "
        "zone takes remain median-aggregated in the parameter-only .fmpreset, "
        "while the companion .kontaktbank retains each authorized source sample "
        "and its runtime Zone mapping. The sample playback layer supports ordered "
        "Cycle Round Robin classes, key/velocity equal-power fades, sample-start "
        "offset from MIDI CC1, loop modes 1-4, loop repeat counts, loop tuning, "
        "and microsecond loop crossfades. It does not import arbitrary Kontakt "
        "Group Start logic, random-cycle conditions, modulator routing, group "
        "envelopes/effects, or one-shot mode."
    )
    sidecar_path = output.with_suffix(output.suffix + ".acoustics.json")
    with sidecar_path.open("r", encoding="utf-8") as sidecar_stream:
        sidecar = json.load(sidecar_stream)
    kontakt_metadata = {
        "format": "PURE PIANO Kontakt zone measurement",
        "map_file": map_file.name,
        "zone_count": len(zones),
        "active_loop_record_count": len(loops),
        "expanded_zone_key_velocity_take_count": len(expanded),
        "round_robin_group_count": len({
            zone["round_robin_class"] for zone in zones
            if zone.get("round_robin_class", 0) > 0
        }),
        "playback_bank": playback_bank_report,
        "unique_key_velocity_profile_count": len({
            (midi, velocity) for _, midi, velocity in expanded
        }),
        "source_sample_sha256": source_hashes,
        "zone_metadata": expanded_metadata,
        "playback_capabilities": [
            "Kontakt group Cycle Round Robin classes; zone alternatives are ordered by their exported group indices.",
            "Key and velocity fade ranges are mixed with equal-power sine weighting.",
            "Loop modes 1-4, loop repeat counts, loop-local tuning and microsecond crossfades.",
            "Sample-start modulation range is controlled by normalized MIDI CC1.",
        ],
        "playback_limitations": [
            "Only the first active loop on each zone is selected by the current runtime.",
            "Kontakt random-cycle, keyswitch/controller group-start logic, arbitrary modulator routing, group envelopes/effects and one-shot playback mode are not imported.",
            "Zone and loop crossfade curves use equal-power sine weighting; exact Kontakt DSP curves and phase behavior are not guaranteed.",
            "The KSP exporter must be run and checked in the target Kontakt installation; live Kontakt-version validation is still required.",
        ],
        "interpretation": interpretation,
        "contains_pcm_audio": False,
        "pcm_asset_file": playback_bank_report["file"],
        "pcm_asset_sha256": playback_bank_report["sha256"],
    }
    sidecar["kontakt_zone_measurement"] = kontakt_metadata
    with sidecar_path.open("w", encoding="utf-8") as sidecar_stream:
        json.dump(sidecar, sidecar_stream, ensure_ascii=False, indent=2)
        sidecar_stream.write("\n")
    report["kontakt_zone_measurement"] = {
        key: value for key, value in kontakt_metadata.items()
        if key != "zone_metadata"
    }
    report["kontakt_zone_measurement"]["zone_metadata_record_count"] = len(expanded_metadata)
    report["kontakt_zone_measurement"]["zone_metadata"] = expanded_metadata
    report["kontakt_playback_bank"] = playback_bank_report
    report["kontakt_runtime_scope"] = interpretation
    report["kontakt_measurement_performance"] = {
        "elapsed_seconds": round(max(time.perf_counter() - started, 1e-9), 4),
        "zone_key_velocity_takes": len(expanded),
        "source_decode_cache_hits": sample_cache.hits,
        "source_decode_cache_misses": sample_cache.misses,
        "source_decode_cache_evictions": sample_cache.evictions,
        "source_decode_cache_bytes": sample_cache.current_bytes,
        "temporary_analysis_audio_bytes": temporary_audio_bytes,
        "source_audio_decode_reused": True,
    }
    report["acoustic_sidecar_sha256"] = sha256_file(sidecar_path)
    report_path = output.with_suffix(output.suffix + ".json")
    with report_path.open("w", encoding="utf-8") as report_stream:
        json.dump(report, report_stream, ensure_ascii=False, indent=2)
        report_stream.write("\n")
    return report

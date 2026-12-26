"""Conservative direct SFZ zone-map ingestion for offline piano measurement.

This reader intentionally supports static key/velocity regions and a small set
of sample-playback opcodes. Dynamic switches, sequence/round-robin logic and
other runtime conditions are rejected instead of silently mis-measured.
"""
from __future__ import annotations

from dataclasses import dataclass
from fractions import Fraction
import hashlib
import math
import re
import tempfile
from pathlib import Path
from typing import Any

import numpy as np
import soundfile as sf

from . import LOSSLESS_AUDIO_SUBTYPES


SFZ_MAX_SOURCE_BYTES = 128 * 1024 * 1024
SFZ_MAX_PROFILE_BYTES = 256 * 1024 * 1024
SFZ_MAX_TEMPORARY_BYTES = 4 * 1024 ** 3
SFZ_NOTE_MIN = 21
SFZ_NOTE_MAX = 108
SFZ_REGION_OPCODES = frozenset({
    "sample", "trigger", "pitch_keycenter", "key", "lokey", "hikey",
    "lovel", "hivel", "tune", "transpose", "volume", "offset",
})
SFZ_METADATA_OPCODES = frozenset({"label", "group_label", "region_label"})


@dataclass(frozen=True)
class SfzRegion:
    sample: Path
    sample_name: str
    root_key: int
    low_key: int
    high_key: int
    low_velocity: int
    high_velocity: int
    tune_cents: float
    transpose: float
    volume_db: float
    offset: int
    region_index: int


def _strip_comments(text: str) -> str:
    """Remove SFZ // and /* */ comments without altering quoted sample paths."""
    result: list[str] = []
    quote: str | None = None
    escaped = False
    block_comment = False
    line_comment = False
    i = 0
    while i < len(text):
        char = text[i]
        following = text[i + 1] if i + 1 < len(text) else ""
        if line_comment:
            if char == "\n":
                result.append(char)
                line_comment = False
            i += 1
            continue
        if block_comment:
            if char == "*" and following == "/":
                block_comment = False
                i += 2
            else:
                if char == "\n":
                    result.append(char)
                i += 1
            continue
        if quote:
            result.append(char)
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == quote:
                quote = None
            i += 1
            continue
        if char in ("'", '"'):
            quote = char
            result.append(char)
            i += 1
            continue
        if char == "/" and following == "/":
            line_comment = True
            i += 2
            continue
        if char == "/" and following == "*":
            block_comment = True
            i += 2
            continue
        result.append(char)
        i += 1
    if block_comment:
        raise ValueError("SFZ contains an unterminated /* comment */ block")
    return "".join(result)


def _load_text_with_includes(path: Path, root: Path,
                             active: tuple[Path, ...] = ()) -> str:
    resolved = path.resolve()
    try:
        resolved.relative_to(root.resolve())
    except ValueError as exc:
        raise ValueError(f"SFZ include escapes the selected library folder: {path}") from exc
    if resolved in active:
        raise ValueError(f"recursive SFZ #include cycle: {resolved}")
    if len(active) >= 16:
        raise ValueError("SFZ include nesting exceeds 16 files")
    try:
        source = resolved.read_text(encoding="utf-8-sig")
    except UnicodeDecodeError as exc:
        raise ValueError(f"SFZ map is not valid UTF-8: {resolved}") from exc

    expanded: list[str] = []
    for line in source.splitlines():
        match = re.match(r'^\s*#include\s+["\']([^"\']+)["\']\s*$', line, re.IGNORECASE)
        if match:
            include_path = (resolved.parent / match.group(1)).resolve()
            expanded.append(_load_text_with_includes(
                include_path, root, active + (resolved,)
            ))
        elif re.match(r"^\s*#(?:define|undef)\b", line, re.IGNORECASE):
            raise ValueError(
                "SFZ #define/#undef macros are not supported yet; expand the map "
                "with your SFZ editor and retry."
            )
        else:
            expanded.append(line)
    return "\n".join(expanded)


def _opcode_pairs(text: str) -> dict[str, str]:
    """Parse one SFZ line; a sample path may contain spaces up to next opcode."""
    starts = list(re.finditer(r"(?<!\S)([A-Za-z_][A-Za-z0-9_]*)\s*=", text))
    result: dict[str, str] = {}
    for index, match in enumerate(starts):
        end = starts[index + 1].start() if index + 1 < len(starts) else len(text)
        value = text[match.end():end].strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in ("'", '"'):
            value = value[1:-1]
        result[match.group(1).lower()] = value
    return result


def _midi_key(value: str, label: str) -> int:
    token = value.strip()
    if re.fullmatch(r"-?\d+", token):
        return int(token)
    match = re.fullmatch(r"([A-Ga-g])([#b]?)(-?\d+)", token)
    if not match:
        raise ValueError(f"invalid SFZ {label}: {value!r}")
    letter, accidental, octave = match.groups()
    semitone = {"C": 0, "D": 2, "E": 4, "F": 5,
                "G": 7, "A": 9, "B": 11}[letter.upper()]
    if accidental == "#":
        semitone += 1
    elif accidental == "b":
        semitone -= 1
    return (int(octave) + 1) * 12 + semitone


def _merge_opcodes(*scopes: dict[str, str]) -> dict[str, str]:
    merged: dict[str, str] = {}
    additive = {"volume", "tune", "transpose"}
    for scope in scopes:
        for key, value in scope.items():
            if key in additive and key in merged:
                merged[key] = str(float(merged[key]) + float(value))
            else:
                merged[key] = value
    return merged


def parse_sfz(sfz_path: Path, sample_root: Path) -> tuple[list[SfzRegion], dict[str, str]]:
    """Parse a static SFZ map, applying control/global/master/group inheritance."""
    sfz_path = sfz_path.resolve()
    root = sample_root.resolve()
    try:
        sfz_path.relative_to(root)
    except ValueError as exc:
        raise ValueError("Select the library folder that contains the SFZ map and its samples.") from exc

    text = _strip_comments(_load_text_with_includes(sfz_path, root))
    control: dict[str, str] = {}
    global_ops: dict[str, str] = {}
    master_ops: dict[str, str] = {}
    group_ops: dict[str, str] = {}
    region_ops: dict[str, str] | None = None
    scope = ""
    regions: list[SfzRegion] = []

    def finish_region() -> None:
        nonlocal region_ops
        if region_ops is None:
            return
        op = region_ops
        region_ops = None
        sample_name = op.get("sample", "").strip()
        if not sample_name or sample_name.lower() in ("*silence", "*default"):
            return
        trigger = op.get("trigger", "attack").lower()
        if trigger == "release":
            return
        if trigger != "attack":
            raise ValueError(
                f"SFZ region {sample_name!r} uses unsupported trigger={trigger!r}; "
                "only static attack regions are measured."
            )
        dynamic = {
            key for key in op
            if key in {"seq_length", "seq_position", "lorand", "hirand"}
            or key.startswith("sw_")
        }
        if dynamic:
            raise ValueError(
                f"SFZ region {sample_name!r} uses dynamic selection "
                f"({', '.join(sorted(dynamic))}); round-robin/switch maps "
                "must be flattened to static regions first."
            )
        unsupported = sorted(
            set(op) - SFZ_REGION_OPCODES - SFZ_METADATA_OPCODES
        )
        if unsupported:
            raise ValueError(
                f"SFZ region {sample_name!r} uses unsupported audio/playback "
                f"opcodes: {', '.join(unsupported)}. This measurement path "
                "supports only static sample/key/velocity/tune/transpose/volume/offset "
                "regions; remove or render those effects/modulations before measurement."
            )
        if "pitch_keycenter" in op:
            root_key = _midi_key(op["pitch_keycenter"], "pitch_keycenter")
        elif "key" in op:
            root_key = _midi_key(op["key"], "key")
        else:
            raise ValueError(
                f"SFZ region {sample_name!r} has no pitch_keycenter/key opcode."
            )
        if "key" in op:
            key_value = _midi_key(op["key"], "key")
            low_key = _midi_key(op.get("lokey", str(key_value)), "lokey")
            high_key = _midi_key(op.get("hikey", str(key_value)), "hikey")
        else:
            low_key = _midi_key(op.get("lokey", "0"), "lokey")
            high_key = _midi_key(op.get("hikey", "127"), "hikey")
        low_key = max(SFZ_NOTE_MIN, low_key)
        high_key = min(SFZ_NOTE_MAX, high_key)
        low_velocity = max(1, int(float(op.get("lovel", "0"))))
        high_velocity = min(127, int(float(op.get("hivel", "127"))))
        if not (SFZ_NOTE_MIN <= root_key <= SFZ_NOTE_MAX):
            raise ValueError(f"SFZ root key is outside supported MIDI 21-108: {sample_name}")
        if not (low_key <= high_key):
            return
        if not (1 <= low_velocity <= high_velocity <= 127):
            raise ValueError(f"SFZ has an invalid velocity range: {sample_name}")

        default_path = control.get("default_path", "")
        sample_token = sample_name.replace("\\", "/")
        sample_path = Path(sample_token)
        if sample_path.is_absolute():
            resolved_sample = sample_path.resolve()
        else:
            resolved_sample = (sfz_path.parent / default_path / sample_path).resolve()
        try:
            resolved_sample.relative_to(root)
        except ValueError as exc:
            raise ValueError(
                f"SFZ sample path escapes the selected folder: {sample_name}"
            ) from exc
        if not resolved_sample.is_file():
            raise ValueError(
                f"SFZ sample is missing: {sample_name} (resolved to {resolved_sample})"
            )
        tune = float(op.get("tune", "0"))
        transpose = float(op.get("transpose", "0"))
        volume = float(op.get("volume", "0"))
        offset = int(float(op.get("offset", "0")))
        if not all(math.isfinite(value) for value in (tune, transpose, volume)):
            raise ValueError(f"SFZ region has non-finite tune/transpose/volume: {sample_name}")
        if offset < 0:
            raise ValueError(f"SFZ region has a negative sample offset: {sample_name}")
        regions.append(SfzRegion(
            sample=resolved_sample,
            sample_name=sample_name,
            root_key=root_key,
            low_key=low_key,
            high_key=high_key,
            low_velocity=low_velocity,
            high_velocity=high_velocity,
            tune_cents=tune,
            transpose=transpose,
            volume_db=volume,
            offset=offset,
            region_index=len(regions),
        ))

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        parts = re.split(r"(<[A-Za-z_][A-Za-z0-9_]*>)", line)
        for part in parts:
            if not part:
                continue
            tag = re.fullmatch(r"<([A-Za-z_][A-Za-z0-9_]*)>", part)
            if tag:
                next_scope = tag.group(1).lower()
                if next_scope == "region":
                    finish_region()
                    region_ops = _merge_opcodes(global_ops, master_ops, group_ops)
                    scope = "region"
                elif next_scope == "global":
                    finish_region()
                    global_ops = {}
                    master_ops = {}
                    group_ops = {}
                    scope = "global"
                elif next_scope == "master":
                    finish_region()
                    master_ops = {}
                    group_ops = {}
                    scope = "master"
                elif next_scope == "group":
                    finish_region()
                    group_ops = {}
                    scope = "group"
                elif next_scope == "control":
                    finish_region()
                    scope = "control"
                else:
                    finish_region()
                    scope = "ignore"
                continue
            values = _opcode_pairs(part)
            if not values:
                continue
            if scope == "control":
                control.update(values)
            elif scope == "global":
                global_ops.update(values)
            elif scope == "master":
                master_ops.update(values)
            elif scope == "group":
                group_ops.update(values)
            elif scope == "region" and region_ops is not None:
                region_ops = _merge_opcodes(region_ops, values)
    finish_region()

    if not regions:
        raise ValueError("SFZ contains no supported attack regions with readable samples.")
    return regions, control


def expand_sfz_profiles(
    regions: list[SfzRegion],
) -> list[tuple[Path, int, int, SfzRegion]]:
    """Expand each static region into one sample/key/mid-velocity measurement."""
    profiles: list[tuple[Path, int, int, SfzRegion]] = []
    velocity_ranges: dict[int, list[tuple[int, int, str]]] = {}
    seen: dict[tuple[int, int], str] = {}
    for region in regions:
        velocity = max(1, min(
            127, (region.low_velocity + region.high_velocity) // 2
        ))
        for midi in range(region.low_key, region.high_key + 1):
            for low, high, previous_sample in velocity_ranges.get(midi, []):
                if max(low, region.low_velocity) <= min(high, region.high_velocity):
                    raise ValueError(
                        f"Overlapping SFZ velocity ranges at MIDI {midi}: "
                        f"{previous_sample!r} ({low}-{high}) and "
                        f"{region.sample_name!r} "
                        f"({region.low_velocity}-{region.high_velocity}). "
                        "Flatten or split crossfade/overlapping layers before measurement."
                    )
            velocity_ranges.setdefault(midi, []).append((
                region.low_velocity, region.high_velocity, region.sample_name
            ))
            key = (midi, velocity)
            if key in seen:
                raise ValueError(
                    f"Duplicate SFZ measurement anchor at MIDI {midi}, velocity {velocity}: "
                    f"{seen[key]!r} and {region.sample_name!r}."
                )
            seen[key] = region.sample_name
            profiles.append((region.sample, midi, velocity, region))
    return profiles


def _render_profile(
    region: SfzRegion, target_key: int, output: Path,
    max_output_bytes: int = SFZ_MAX_PROFILE_BYTES,
) -> int:
    if region.sample.suffix.lower() == ".ncw":
        raise ValueError(
            f"{region.sample_name}: SFZ pitch-map transformation requires a "
            "SoundFile-readable WAV/AIFF/FLAC/CAF/AU export; standalone NCW "
            "measurement is available only without an SFZ/Kontakt zone map."
        )
    info = sf.info(str(region.sample))
    if info.subtype not in LOSSLESS_AUDIO_SUBTYPES:
        raise ValueError(
            f"{region.sample_name}: only lossless linear PCM/IEEE float samples "
            f"are supported, got {info.subtype}"
        )
    if info.channels not in (1, 2) or not (22050 <= info.samplerate <= 192000):
        raise ValueError(
            f"{region.sample_name}: expected mono/stereo audio at 22.05-192 kHz"
        )
    source_bytes = int(info.frames) * int(info.channels) * np.dtype(np.float64).itemsize
    if source_bytes <= 0 or source_bytes > SFZ_MAX_SOURCE_BYTES:
        raise ValueError(
            f"{region.sample_name}: decoded float64 source size {source_bytes} "
            f"exceeds the {SFZ_MAX_SOURCE_BYTES}-byte SFZ source limit"
        )
    audio, sample_rate = sf.read(
        str(region.sample), dtype="float64", always_2d=True
    )
    if len(audio) != int(info.frames) or not np.isfinite(audio).all():
        raise ValueError(f"{region.sample_name}: source sample is truncated or non-finite")
    if region.offset >= len(audio):
        raise ValueError(f"{region.sample_name}: SFZ offset consumes the entire sample")
    if region.offset:
        audio = audio[region.offset:, :]

    semitones = (
        target_key - region.root_key + region.transpose + region.tune_cents / 100.0
    )
    ratio = 2.0 ** (semitones / 12.0)
    if not math.isfinite(ratio) or ratio <= 0:
        raise ValueError(f"{region.sample_name}: invalid SFZ pitch ratio")
    if abs(semitones) > 0.001:
        fraction = Fraction(ratio).limit_denominator(8192)
        output_frames = math.ceil(len(audio) * fraction.denominator / fraction.numerator)
        projected_bytes = output_frames * int(info.channels) * np.dtype(np.float64).itemsize
        if projected_bytes > SFZ_MAX_PROFILE_BYTES:
            raise ValueError(
                f"{region.sample_name}: pitch-shifted sample requires "
                f"{projected_bytes} bytes; the SFZ profile limit is "
                f"{SFZ_MAX_PROFILE_BYTES} bytes"
            )
        try:
            from scipy.signal import resample_poly
        except ImportError as exc:
            raise ValueError(
                "SFZ pitch/tune mapping requires SciPy. Install the optional "
                "dependency with: python -m pip install -r requirements-kontakt.txt"
            ) from exc
        audio = resample_poly(
            audio, up=fraction.denominator, down=fraction.numerator, axis=0
        ).astype(np.float64, copy=False)
    gain = 10.0 ** (region.volume_db / 20.0)
    if not math.isfinite(gain):
        raise ValueError(f"{region.sample_name}: invalid SFZ volume")
    if gain != 1.0:
        audio *= np.float64(gain)
    if not np.isfinite(audio).all():
        raise ValueError(f"{region.sample_name}: SFZ transform produced non-finite audio")
    projected_file_bytes = int(audio.nbytes) + 4096
    if projected_file_bytes > max_output_bytes:
        raise ValueError(
            f"{region.sample_name}: transformed WAV requires about "
            f"{projected_file_bytes} bytes; remaining SFZ temporary-audio budget "
            f"is {max_output_bytes} bytes"
        )
    output.parent.mkdir(parents=True, exist_ok=True)
    # Preserve source precision through the mapping transform; the shared
    # analyzer then reads this temporary profile as float64 without truncation.
    sf.write(str(output), audio, int(sample_rate), format="WAV", subtype="DOUBLE")
    return output.stat().st_size


def prepare_sfz_profiles(
    sfz_path: Path, sample_root: Path, output_root: Path
) -> tuple[list[tuple[Path, int, int]], dict[str, Any]]:
    """Render SFZ-mapped note takes to bounded temporary WAV files; no CSV."""
    regions, control = parse_sfz(sfz_path, sample_root)
    expanded = expand_sfz_profiles(regions)
    output_root.mkdir(parents=True, exist_ok=True)
    total_bytes = 0
    profiles: list[tuple[Path, int, int]] = []
    source_hashes: dict[str, str] = {}
    for index, (source, midi, velocity, region) in enumerate(expanded, start=1):
        relative_name = region.sample_name.replace("\\", "/")
        if relative_name not in source_hashes:
            digest = hashlib.sha256()
            with source.open("rb") as stream:
                for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                    digest.update(chunk)
            source_hashes[relative_name] = digest.hexdigest()
        output = output_root / f"region-{region.region_index:05d}-midi-{midi:03d}-vel-{velocity:03d}.wav"
        remaining_bytes = SFZ_MAX_TEMPORARY_BYTES - total_bytes
        total_bytes += _render_profile(
            region, midi, output,
            max_output_bytes=min(SFZ_MAX_PROFILE_BYTES, remaining_bytes),
        )
        if total_bytes > SFZ_MAX_TEMPORARY_BYTES:
            raise ValueError(
                f"SFZ temporary transformed audio exceeds the "
                f"{SFZ_MAX_TEMPORARY_BYTES}-byte per-run limit"
            )
        profiles.append((output, midi, velocity))
        if index > 100_000:
            raise ValueError("SFZ map expands to more than 100,000 profiles")
    sfz_digest = hashlib.sha256()
    with sfz_path.open("rb") as sfz_stream:
        for chunk in iter(lambda: sfz_stream.read(1024 * 1024), b""):
            sfz_digest.update(chunk)
    metadata = {
        "sfz_map": sfz_path.name,
        "sfz_map_sha256": sfz_digest.hexdigest(),
        "sfz_region_count": len(regions),
        "sfz_profile_count": len(profiles),
        "sfz_sample_count": len(source_hashes),
        "sfz_source_sha256": source_hashes,
        "sfz_supported_opcodes": [
            "sample", "trigger", "default_path", "lokey", "hikey", "key",
            "pitch_keycenter", "lovel", "hivel", "tune", "transpose",
            "volume", "offset",
        ],
        "sfz_limitations": (
            "Only static sample/key/velocity/tune/transpose/volume/offset regions "
            "are reproduced. Round-robin, sequence, switch, random-selection, "
            "effects, envelopes, filters, crossfades and other unsupported playback "
            "opcodes are rejected; overlapping velocity ranges are rejected."
        ),
    }
    return profiles, metadata

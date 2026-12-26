#!/usr/bin/env python3
"""Measure the CC0 VCSL Kawai Grand piano into a parametric .fmpreset.

The SFZ defines the actual key/velocity zones. Source root-note WAVs are
resampled only where the SFZ maps a sample to a neighboring key, matching the
sample-player pitch/time change. The generated preset contains parameters only.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from fractions import Fraction
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parent.parent
VCSL_COMMIT = "dfcf4a4918771eee884b96ad4493de82ef84daf6"
VCSL_RAW = f"https://raw.githubusercontent.com/sgossner/VCSL/{VCSL_COMMIT}/"
SFZ_PATH = "Chordophones/Zithers/Grand Piano, Kawai.sfz"
SAMPLE_PREFIX = "Grand Piano, Kawai/Sustains/"
NOTE_MIN = 21
NOTE_MAX = 108
USER_AGENT = "Fmvst-parametric-measurement/1.0 (VCSL Kawai Grand offline analysis)"


@dataclass(frozen=True)
class SfzRegion:
    sample: str
    root_key: int
    low_key: int
    high_key: int
    low_velocity: int
    high_velocity: int
    tune_cents: float
    volume_db: float
    offset: int


def _read_opcodes(block: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for raw_line in block.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("//") or line.startswith("#"):
            continue
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        result[key.strip().lower()] = value.strip().strip('"')
    return result


def parse_sfz_regions(text: str) -> list[SfzRegion]:
    """Return active sustain-note regions; release zones are not note takes."""
    regions: list[SfzRegion] = []
    for block in re.split(r"(?im)^\s*<region>\s*$", text)[1:]:
        op = _read_opcodes(block)
        sample = op.get("sample", "")
        if not sample.startswith(SAMPLE_PREFIX):
            continue
        required = ("pitch_keycenter",)
        if any(name not in op for name in required):
            raise ValueError(f"SFZ sustain region lacks pitch_keycenter: {sample}")
        root = int(float(op["pitch_keycenter"]))
        low_key = max(NOTE_MIN, int(float(op.get("lokey", str(root)))))
        high_key = min(NOTE_MAX, int(float(op.get("hikey", str(root)))))
        low_velocity = max(0, int(float(op.get("lovel", "0"))))
        high_velocity = min(127, int(float(op.get("hivel", "127"))))
        tune_cents = float(op.get("tune", "0"))
        volume_db = float(op.get("volume", "0"))
        offset = max(0, int(float(op.get("offset", "0"))))
        if not (21 <= root <= 108 and 21 <= low_key <= high_key <= 108):
            raise ValueError(f"unsupported MIDI key range in SFZ region: {sample}")
        if not (0 <= low_velocity <= high_velocity <= 127):
            raise ValueError(f"invalid velocity range in SFZ region: {sample}")
        regions.append(SfzRegion(
            sample=sample,
            root_key=root,
            low_key=low_key,
            high_key=high_key,
            low_velocity=low_velocity,
            high_velocity=high_velocity,
            tune_cents=tune_cents,
            volume_db=volume_db,
            offset=offset,
        ))
    if not regions:
        raise ValueError("No active Kawai sustain regions were found in the VCSL SFZ.")
    return regions


def expand_profile_map(
    regions: list[SfzRegion], low_key: int = NOTE_MIN, high_key: int = NOTE_MAX
) -> list[tuple[int, int, SfzRegion]]:
    """Expand SFZ key/velocity zones into one measured profile per mapped zone."""
    profiles: list[tuple[int, int, SfzRegion]] = []
    for midi in range(low_key, high_key + 1):
        matches = sorted(
            (r for r in regions if r.low_key <= midi <= r.high_key),
            key=lambda r: (r.low_velocity, r.high_velocity, r.sample),
        )
        if not matches:
            raise ValueError(f"SFZ does not cover MIDI key {midi}.")
        expected_velocity = 1
        for region in matches:
            effective_low = max(1, region.low_velocity)
            if effective_low < expected_velocity:
                raise ValueError(f"Overlapping SFZ velocity zones at MIDI {midi}.")
            if effective_low > expected_velocity:
                raise ValueError(
                    f"Velocity gap at MIDI {midi}: {expected_velocity}-{effective_low - 1}."
                )
            velocity = max(1, min(127, (region.low_velocity + region.high_velocity) // 2))
            profiles.append((midi, velocity, region))
            expected_velocity = region.high_velocity + 1
        if expected_velocity <= 127:
            raise ValueError(
                f"SFZ velocity zones at MIDI {midi} stop at {expected_velocity - 1}."
            )
    keys = [(midi, velocity) for midi, velocity, _ in profiles]
    if len(keys) != len(set(keys)):
        raise ValueError("SFZ mapping produces duplicate MIDI/velocity profiles.")
    return profiles


def fetch_bytes(url: str, attempts: int = 5) -> bytes:
    for attempt in range(attempts):
        request = urllib.request.Request(
            url, headers={"User-Agent": USER_AGENT, "Accept": "*/*"}
        )
        try:
            with urllib.request.urlopen(request, timeout=120) as response:
                if response.status != 200:
                    raise RuntimeError(f"HTTP {response.status}: {url}")
                payload = response.read()
                if not payload:
                    raise RuntimeError(f"empty download: {url}")
                return payload
        except (urllib.error.URLError, TimeoutError, RuntimeError) as exc:
            if attempt + 1 == attempts:
                raise RuntimeError(f"download failed after {attempts} attempts: {url}: {exc}") from exc
            time.sleep(2 ** attempt)
    raise AssertionError("unreachable")


def source_url(sample: str) -> str:
    repository_path = "Chordophones/Zithers/" + sample
    return VCSL_RAW + urllib.parse.quote(repository_path, safe="/")


def download_one(sample: str, source_dir: Path) -> tuple[str, int, str]:
    relative = Path(sample)
    destination = source_dir / relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    if not destination.is_file() or destination.stat().st_size < 4096:
        payload = fetch_bytes(source_url(sample))
        if len(payload) < 4096:
            raise RuntimeError(f"unexpectedly small VCSL sample: {sample} ({len(payload)} bytes)")
        destination.write_bytes(payload)
    payload_hash = hashlib.sha256(destination.read_bytes()).hexdigest()
    return sample, destination.stat().st_size, payload_hash


def _make_shifted_profile(
    source_path: Path,
    output_path: Path,
    target_key: int,
    region: SfzRegion,
) -> None:
    # SFZ metadata parsing/tests do not need SciPy; import only for resampling.
    from scipy.signal import resample_poly

    audio, sample_rate = sf.read(str(source_path), dtype="float32", always_2d=True)
    if region.offset:
        if region.offset >= len(audio):
            raise ValueError(f"SFZ offset consumes entire sample: {region.sample}")
        audio = audio[region.offset:, :]
    if not len(audio):
        raise ValueError(f"empty audio after SFZ offset: {region.sample}")

    semitones = (target_key - region.root_key) + region.tune_cents / 100.0
    ratio = 2.0 ** (semitones / 12.0)
    if not math.isfinite(ratio) or ratio <= 0:
        raise ValueError(f"invalid SFZ pitch ratio for {region.sample}")
    if abs(semitones) > 0.001:
        fraction = Fraction(ratio).limit_denominator(8192)
        # SFZ sample playback changes both pitch and duration. Reproduce that
        # playback-rate conversion before measuring the target key.
        audio = resample_poly(
            audio, up=fraction.denominator, down=fraction.numerator, axis=0
        ).astype(np.float32, copy=False)

    gain = 10.0 ** (region.volume_db / 20.0)
    if not math.isfinite(gain):
        raise ValueError(f"invalid SFZ volume for {region.sample}")
    audio *= np.float32(gain)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    sf.write(str(output_path), audio, sample_rate, subtype="FLOAT")


def measure_prepared_profiles(
    processed_dir: Path,
    output: Path,
    prepared_profiles: list[tuple[Path, int, int]],
):
    """Measure SFZ-derived WAVs directly without an intermediate mapping CSV."""
    sys.path.insert(0, str(ROOT))
    from measurement_engine.cli import measure_folder

    return measure_folder(
        input_dir=processed_dir,
        output=output,
        preset_name="Preset 3 - VCSL Grand Piano Kawai",
        mapping_file=None,
        body_modes_file=None,
        profile_list=prepared_profiles,
        input_folder_name="VCSL Kawai Grand SFZ",
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--work-dir", type=Path, default=Path("build/vcsl-kawai-grand-source")
    )
    parser.add_argument(
        "--output", type=Path,
        default=Path("build/Preset 3 - VCSL Kawai Grand.fmpreset"),
    )
    args = parser.parse_args()

    work_dir = args.work_dir.resolve()
    source_dir = work_dir / "source"
    processed_dir = work_dir / "mapped"
    source_dir.mkdir(parents=True, exist_ok=True)
    processed_dir.mkdir(parents=True, exist_ok=True)
    args.output.parent.mkdir(parents=True, exist_ok=True)

    print("Downloading pinned VCSL Kawai Grand SFZ map...", flush=True)
    sfz_text = fetch_bytes(VCSL_RAW + urllib.parse.quote(SFZ_PATH, safe="/")).decode(
        "utf-8", errors="strict"
    )
    regions = parse_sfz_regions(sfz_text)
    profiles = expand_profile_map(regions)
    source_samples = sorted({region.sample for _, _, region in profiles})
    print(
        f"SFZ map covers {NOTE_MAX - NOTE_MIN + 1} keys with "
        f"{len(profiles)} key/velocity profiles from {len(source_samples)} sustain samples.",
        flush=True,
    )

    print("Downloading source sustain WAV files...", flush=True)
    source_hashes: dict[str, str] = {}
    errors: list[str] = []
    with ThreadPoolExecutor(max_workers=6) as pool:
        futures = {
            pool.submit(download_one, sample, source_dir): sample
            for sample in source_samples
        }
        for future in as_completed(futures):
            try:
                sample, size, digest = future.result()
                source_hashes[sample] = digest
                print(f"Downloaded {sample} ({size} bytes)", flush=True)
            except Exception as exc:
                errors.append(str(exc))
    if errors:
        raise RuntimeError(
            f"{len(errors)} VCSL sample downloads failed; no preset will be written:\n"
            + "\n".join(errors[:20])
        )

    print("Applying the SFZ key-zone playback transposition...", flush=True)
    prepared_profiles: list[tuple[Path, int, int]] = []
    profile_map: list[dict[str, object]] = []
    for index, (midi, velocity, region) in enumerate(profiles, start=1):
        source_path = source_dir / Path(region.sample)
        file_name = f"MIDI{midi:03d}_vel{velocity:03d}.wav"
        output_path = processed_dir / file_name
        _make_shifted_profile(source_path, output_path, midi, region)
        prepared_profiles.append((output_path, midi, velocity))
        profile_map.append({
            "file": file_name,
            "midi": midi,
            "velocity": velocity,
            "source_sample": region.sample,
            "source_root_key": region.root_key,
            "sfz_velocity_low": region.low_velocity,
            "sfz_velocity_high": region.high_velocity,
            "sfz_tune_cents": region.tune_cents,
            "sfz_volume_db": region.volume_db,
            "sfz_offset_frames": region.offset,
        })
        if index % 40 == 0 or index == len(profiles):
            print(f"Prepared {index}/{len(profiles)} mapped profiles", flush=True)

    # Reuse the shared analyzer and normal v3 preset writer with explicit
    # SFZ-derived profiles. The SFZ itself is the mapping; no CSV is generated.
    report = measure_prepared_profiles(
        processed_dir, args.output.resolve(), prepared_profiles
    )
    report["source_library"] = {
        "collection": "Versilian Community Sample Library (VCSL)",
        "instrument": "Grand Piano, Kawai",
        "license": "CC0-1.0",
        "repository": "https://github.com/sgossner/VCSL",
        "repository_commit": VCSL_COMMIT,
        "sfz_map": SFZ_PATH,
        "sfz_map_url": VCSL_RAW + urllib.parse.quote(SFZ_PATH, safe="/"),
        "sfz_region_count_including_release": 222,
        "sustain_source_sample_count": len(source_samples),
        "sustain_root_key_count": len({r.root_key for r in regions}),
        "measured_profile_count": len(profiles),
        "sfz_profile_map": profile_map,
        "key_coverage_count": report["key_coverage_count"],
        "velocity_zones": "Original SFZ low/high velocity ranges; each is represented by its midpoint anchor.",
        "transposition_method": (
            "The 38 recorded root notes are mapped by the source SFZ across the 88-key range. "
            "For keys within each SFZ zone, the source WAV is resampled at the SFZ playback "
            "pitch ratio (including per-region tune cents), and its volume/offset settings "
            "are applied before analysis. These are derived mapped-key measurements, not "
            "additional independently recorded notes."
        ),
        "not_measured": (
            "The SFZ release samples, pedal-noise samples, and mechanical-event samples "
            "are not included in this note-only v3 preset."
        ),
        "source_sample_sha256": source_hashes,
        "contains_source_pcm": False,
    }
    report_path = args.output.resolve().with_suffix(args.output.suffix + ".json")
    report_path.write_text(
        json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8"
    )

    if report["key_coverage_count"] != 88:
        raise RuntimeError(f"expected 88-key coverage, got {report['key_coverage_count']}")
    if report["source_audio_profiles"] != len(profiles):
        raise RuntimeError("measured profile count does not match the SFZ expansion")
    payload = args.output.resolve().read_bytes()
    if payload[:8] != b"FMVSTP3\0":
        raise RuntimeError("unexpected preset signature")
    print(json.dumps({
        "preset_file": str(args.output.resolve()),
        "preset_bytes": len(payload),
        "source_sustain_files": len(source_samples),
        "recorded_root_keys": len({r.root_key for r in regions}),
        "measured_profiles": len(profiles),
        "key_coverage_count": report["key_coverage_count"],
        "velocity_values_covered": report["velocity_values_covered"],
        "sha256": hashlib.sha256(payload).hexdigest(),
        "source_sha256_count": len(source_hashes),
        "contains_source_pcm": False,
    }, ensure_ascii=False, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

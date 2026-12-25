"""Offline Salamander Grand Piano v3 measurement into an independent Fmvst preset.

The source library is the CC-BY-3.0 Salamander Grand Piano v3 SFZ package.
Samples are decoded only for analysis; the resulting .fmpreset contains scalar
model parameters and never embeds PCM audio or sample playback data.
"""
from __future__ import annotations

import argparse
import copy
import hashlib
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from measurement_engine.acoustic_features import analyze_event
from measurement_engine.cli import nearest_legacy_layer
from measurement_engine.preset import write_preset
from tools import generate_meta_piano_data as analysis


VELOCITY_LAYER_PATTERN = re.compile(
    r'#include\s+"Data/vel_(\d{2})\.txt"\s+lovel=(\d+)\s+hivel=(\d+)',
    re.IGNORECASE,
)
REGION_PATTERN = re.compile(r"^\s*<region>\s+(.*)$", re.IGNORECASE)
ATTRIBUTE_PATTERN = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s]+)")
NOTE_SAMPLE_PATTERN = re.compile(
    r"sample=([A-G](?:#)?-?\d+)\$VEL\.\$EXT", re.IGNORECASE
)
NOTE_NAMES = ("C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B")
NOTE_TO_PC = {name: i for i, name in enumerate(NOTE_NAMES)}


def _attributes(line: str) -> dict[str, str]:
    return {key.lower(): value for key, value in ATTRIBUTE_PATTERN.findall(line)}


def parse_sfz_layout(root: Path, sfz_path: Path | None = None):
    """Read the v3 SFZ's 16 velocity ranges and 30 mapped note regions."""
    root = root.resolve()
    if sfz_path is None:
        candidates = sorted(root.glob("*.sfz"))
        if len(candidates) != 1:
            raise ValueError(
                "Select the extracted Salamander package root containing exactly one .sfz file."
            )
        sfz_path = candidates[0]
    elif not sfz_path.is_absolute():
        sfz_path = root / sfz_path
    sfz_path = sfz_path.resolve()
    if not sfz_path.is_file():
        raise ValueError(f"SFZ definition not found: {sfz_path}")
    if not (root / "Data" / "notes.txt").is_file():
        raise ValueError("The selected folder must contain Data/notes.txt.")
    if not (root / "Data" / "region.txt").is_file():
        raise ValueError("The selected folder must contain Data/region.txt.")

    definition = sfz_path.read_text(encoding="utf-8-sig")
    default_path_match = re.search(
        r"(?m)^\s*default_path\s*=\s*([^\s;]+)", definition
    )
    extension_match = re.search(
        r"(?m)^\s*#define\s+\$EXT\s+(\w+)", definition
    )
    sample_dir = (root / (default_path_match.group(1) if default_path_match else "Samples/")).resolve()
    extension = extension_match.group(1).lower() if extension_match else "flac"

    notes_text = (root / "Data" / "notes.txt").read_text(encoding="utf-8-sig")
    velocity_layers = []
    for match in VELOCITY_LAYER_PATTERN.finditer(notes_text):
        layer_index, low, high = map(int, match.groups())
        if not 1 <= layer_index <= 16 or not 1 <= low <= high <= 127:
            raise ValueError(f"Invalid Salamander velocity layer: {match.group(0)}")
        velocity_layers.append({
            "index": layer_index,
            "low": low,
            "high": high,
            "velocity": (low + high) // 2,
        })
    velocity_layers.sort(key=lambda item: item["index"])
    if [item["index"] for item in velocity_layers] != list(range(1, 17)):
        raise ValueError("Expected all 16 Salamander velocity layers.")
    if len({item["velocity"] for item in velocity_layers}) != 16:
        raise ValueError("Salamander velocity ranges do not produce unique MIDI values.")

    region_text = (root / "Data" / "region.txt").read_text(encoding="utf-8-sig")
    regions = []
    for raw_line in region_text.splitlines():
        match = REGION_PATTERN.match(raw_line)
        if not match:
            continue
        attrs = _attributes(match.group(1))
        sample_match = NOTE_SAMPLE_PATTERN.search(match.group(1))
        if not sample_match:
            continue
        low = int(attrs["lokey"])
        high = int(attrs["hikey"])
        center = int(attrs["pitch_keycenter"])
        note_name = sample_match.group(1)
        sample_stem = f"{note_name}{{velocity_tag}}.{extension}"
        if not (21 <= low <= center <= high <= 108):
            raise ValueError(f"Invalid SFZ key region: {raw_line}")
        regions.append({
            "low": low,
            "high": high,
            "center": center,
            "sample_stem": sample_stem,
        })
    regions.sort(key=lambda item: item["low"])
    if not regions:
        raise ValueError("No pitched sample regions were found in Data/region.txt.")

    key_regions = {}
    for region in regions:
        for midi in range(region["low"], region["high"] + 1):
            if midi in key_regions:
                raise ValueError(f"Overlapping SFZ regions at MIDI note {midi}.")
            key_regions[midi] = region
    missing = sorted(set(range(21, 109)) - set(key_regions))
    if missing:
        raise ValueError(f"SFZ note map is incomplete; missing MIDI keys: {missing}")

    for layer in velocity_layers:
        velocity_file = root / "Data" / f"vel_{layer['index']:02d}.txt"
        velocity_text = velocity_file.read_text(encoding="utf-8-sig")
        velocity_tag_match = re.search(
            r"(?m)^\s*#define\s+\$VEL\s+(\w+)", velocity_text
        )
        if not velocity_tag_match:
            raise ValueError(f"{velocity_file.name} is missing its $VEL macro.")
        layer["tag"] = velocity_tag_match.group(1)

    return {
        "root": root,
        "sfz": sfz_path,
        "sample_dir": sample_dir,
        "extension": extension,
        "velocity_layers": velocity_layers,
        "regions": regions,
        "key_regions": key_regions,
    }


def _sfz_event_samples(root: Path, sample_dir: Path, extension: str):
    """Collect release, string-resonance, and sustain-pedal source captures."""
    event_sources = []

    hammer_text = (root / "Data" / "hammer.txt").read_text(encoding="utf-8-sig")
    for line in hammer_text.splitlines():
        match = REGION_PATTERN.match(line)
        if not match:
            continue
        attrs = _attributes(match.group(1))
        sample = attrs.get("sample", "")
        if not sample:
            continue
        midi = int(attrs["key"])
        event_sources.append({
            "event_type": "release",
            "midi": midi,
            "velocity": 0,
            "sample": sample.replace("$EXT", extension),
            "take_id": f"release-key-{midi}",
        })

    string_text = (root / "Data" / "str_res.txt").read_text(encoding="utf-8-sig")
    current_velocity = 0
    for line in string_text.splitlines():
        if "<group>" in line.lower():
            attrs = _attributes(line)
            if "lovel" in attrs:
                current_velocity = int(attrs["lovel"])
            elif "hivel" in attrs:
                current_velocity = int(attrs["hivel"])
            else:
                current_velocity = 0
        match = REGION_PATTERN.match(line)
        if not match:
            continue
        attrs = _attributes(match.group(1))
        sample = attrs.get("sample", "")
        if not sample:
            continue
        midi = int(attrs.get("pitch_keycenter", attrs.get("lokey", 0)))
        event_sources.append({
            "event_type": "string_contact",
            "midi": midi,
            "velocity": current_velocity,
            "sample": sample.replace("$EXT", extension),
            "take_id": f"string-resonance-{Path(sample).stem}",
        })

    pedal_text = (root / "Data" / "pedal.txt").read_text(encoding="utf-8-sig")
    pedal_kind = None
    for line in pedal_text.splitlines():
        if "<group>" in line.lower():
            attrs = _attributes(line)
            label = attrs.get("group_label", "").lower()
            pedal_kind = (
                "pedal_sustain_down" if label == "pedald"
                else "pedal_sustain_up" if label == "pedalu"
                else None
            )
        match = REGION_PATTERN.match(line)
        if not match or pedal_kind is None:
            continue
        sample = _attributes(match.group(1)).get("sample", "")
        if sample:
            event_sources.append({
                "event_type": pedal_kind,
                "midi": 0,
                "velocity": 0,
                "sample": sample.replace("$EXT", extension),
                "take_id": f"{pedal_kind}-{Path(sample).stem}",
            })

    resolved = []
    for event in event_sources:
        path = (sample_dir / event["sample"]).resolve()
        if not path.is_file():
            raise ValueError(f"Required SFZ event sample is missing: {path}")
        event = dict(event)
        event["path"] = path
        resolved.append(event)
    return resolved


def measure_salamander(root: Path, output: Path, preset_name: str,
                       sfz_path: Path | None = None) -> dict:
    layout = parse_sfz_layout(root, sfz_path)
    root = layout["root"]
    sample_dir = layout["sample_dir"]
    layers = layout["velocity_layers"]

    source_profiles = {}
    source_hashes = {}
    measurements = []
    sample_rates = set()
    for layer in layers:
        for region_index, region in enumerate(layout["regions"], start=1):
            sample_name = region["sample_stem"].format(velocity_tag=layer["tag"])
            sample_path = (sample_dir / sample_name).resolve()
            if not sample_path.is_file():
                raise ValueError(f"Required Salamander note sample is missing: {sample_path}")
            payload = sample_path.read_bytes()
            info = analysis.sf.info(str(sample_path))
            sample_rates.add(int(info.samplerate))
            layer_slot = nearest_legacy_layer(layer["velocity"])
            canonical = analysis.parse_filename(
                f"INSPiano_Vel{layer_slot:02d}_A0_01.wav"
            )
            del canonical  # Validate the shared filename parser's layer convention.
            canonical_name = analysis.canonical_filename(region["center"], layer_slot) if hasattr(analysis, "canonical_filename") else None
            if canonical_name is None:
                from measurement_engine.cli import canonical_filename
                canonical_name = canonical_filename(region["center"], layer_slot)
            measured = analysis.analyze_wav(
                canonical_name, payload, strict_format=False
            )
            measured.update({
                "midi": region["center"],
                "layer": layer_slot,
                "velocity": layer["velocity"],
                "file": f"Samples/{sample_name}",
                "sampled_key": region["center"],
                "sfz_region": region_index,
            })
            source_profiles[(region_index, layer["index"])] = measured
            source_hashes[f"Samples/{sample_name}"] = hashlib.sha256(payload).hexdigest()

    # The SFZ plays each minor-third recording across its declared key range.
    # Expand that mapping into an explicit 88-key x 16-velocity parametric bank.
    for midi in range(21, 109):
        region = layout["key_regions"][midi]
        region_index = layout["regions"].index(region) + 1
        for layer in layers:
            source = source_profiles[(region_index, layer["index"])]
            item = copy.deepcopy(source)
            item["midi"] = midi
            item["velocity"] = layer["velocity"]
            item["layer"] = nearest_legacy_layer(layer["velocity"])
            item["file"] = f"Samples/{region['sample_stem'].format(velocity_tag=layer['tag'])}"
            item["sampled_key"] = region["center"]
            item["sfz_key_range"] = [region["low"], region["high"]]
            measurements.append(item)

    event_sources = _sfz_event_samples(root, sample_dir, layout["extension"])
    event_takes = []
    event_hashes = {}
    variant_counts = defaultdict(int)
    for event in event_sources:
        payload = event["path"].read_bytes()
        model = analyze_event(payload, event["event_type"])
        identity = (
            event["event_type"], int(event["midi"]), int(event["velocity"])
        )
        variant = variant_counts[identity]
        variant_counts[identity] += 1
        event_takes.append({
            "event_type": event["event_type"],
            "midi": int(event["midi"]),
            "velocity": int(event["velocity"]),
            "variant_index": variant,
            "take_id": event["take_id"],
            **model,
        })
        event_hashes[str(event["path"].relative_to(root)).replace("\\", "/")] = (
            hashlib.sha256(payload).hexdigest()
        )

    band_edges = np.geomspace(35.0, min(18000.0, min(sample_rates) * 0.44), 25)
    microphones = [{
        "id": "akg-c414-ab-stereo",
        "type": "stereo-pair",
        "model": "2 x AKG C414 (AB)",
        "position": "approximately 12 cm above the strings",
        "distance_m": 0.12,
        "is_reference": True,
        "relative_gain_db": 0.0,
        "relative_delay_ms": 0.0,
        "band_centers_hz": [
            float(np.sqrt(band_edges[i] * band_edges[i + 1]))
            for i in range(24)
        ],
        "relative_band_gain_db": [0.0] * 24,
    }]

    acoustic_metadata = {
        "event_takes": event_takes,
        "microphones": microphones,
    }
    report = write_preset(
        measurements, output, preset_name, None, acoustic_metadata
    )
    report.update({
        "source_library": "Salamander Grand Piano v3",
        "source_author": "Alexander Holm",
        "source_license": "CC-BY-3.0",
        "source_repository": "https://github.com/sfzinstruments/SalamanderGrandPiano",
        "source_sfz": str(layout["sfz"].name),
        "source_sample_rates_hz": sorted(sample_rates),
        "key_range": [21, 108],
        "velocity_layer_count": 16,
        "measured_key_count": 88,
        "note_profile_count": len(measurements),
        "source_note_sample_count": len(source_hashes),
        "event_sample_count": len(event_sources),
        "event_type_count": len({event["event_type"] for event in event_takes}),
        "source_sha256": {**source_hashes, **event_hashes},
        "contains_pcm_audio": False,
        "runtime_sample_playback": False,
    })
    report_path = output.with_suffix(output.suffix + ".json")
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2),
                           encoding="utf-8")
    return report


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Measure Salamander Grand Piano v3 SFZ samples into Preset 2."
    )
    parser.add_argument("--input-dir", type=Path, required=True,
                        help="Extracted SalamanderGrandPiano package root.")
    parser.add_argument("--sfz", type=Path, default=None,
                        help="Optional SFZ definition path (relative to --input-dir).")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--name", default="Salamander Grand Piano")
    args = parser.parse_args(argv)
    try:
        report = measure_salamander(
            args.input_dir, args.output, args.name, args.sfz
        )
        print(json.dumps(report, ensure_ascii=False, indent=2))
        print(f"Preset: {args.output} ({report['preset_bytes']} bytes)")
        print(f"SHA-256: {report['sha256']}")
        return 0
    except Exception as exc:
        print(f"Salamander measurement failed: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())

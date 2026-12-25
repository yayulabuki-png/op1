"""Command-line worker for the standalone measurement menu.

Input names can use the Meta Piano convention (INSPiano_Vel01_C3_01.wav) or
a user CSV with file,midi and either velocity (1-127) or legacy layer (1-4).
For Kontakt, it also accepts a KSP-exported PURE PIANO .nka zone map. Only authorized WAV/AIFF audio is analyzed.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import re
import sys
from pathlib import Path
from typing import Optional

# Running this file directly from the packaged measurement_engine folder must
# still resolve sibling project packages such as tools/.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from tools import generate_meta_piano_data as analysis
from measurement_engine.preset import write_preset

SUPPORTED = {".wav", ".aif", ".aiff"}
NOTE_PC = {"C": 0, "Cs": 1, "D": 2, "Ds": 3, "E": 4, "F": 5,
           "Fs": 6, "G": 7, "Gs": 8, "A": 9, "As": 10, "B": 11}
NOTE_NAMES = ("C", "Cs", "D", "Ds", "E", "F", "Fs", "G", "Gs", "A", "As", "B")
VELOCITY_CENTERS = {1: 16, 2: 48, 3: 80, 4: 112}

def canonical_filename(midi: int, layer: int) -> str:
    if not 21 <= midi <= 108 or not 1 <= layer <= 4:
        raise ValueError("MIDI must be 21–108 and layer must be 1–4")
    octave = midi // 12 - 1
    return f"INSPiano_Vel{layer:02d}_{NOTE_NAMES[midi % 12]}{octave}_01.wav"

def normalize_layer(value: int) -> int:
    if 1 <= value <= 4:
        return value
    if 16 <= value <= 32:
        return 1
    if 33 <= value <= 64:
        return 2
    if 65 <= value <= 96:
        return 3
    if 97 <= value <= 127:
        return 4
    raise ValueError(f"invalid velocity/layer value: {value}")


def normalize_velocity(value: int) -> int:
    value = int(value)
    if not 1 <= value <= 127:
        raise ValueError(f"velocity must be in the MIDI range 1-127: {value}")
    return value


def velocity_from_layer(layer: int) -> int:
    return VELOCITY_CENTERS[normalize_layer(layer)]


def nearest_legacy_layer(velocity: int) -> int:
    velocity = normalize_velocity(velocity)
    return min(VELOCITY_CENTERS, key=lambda layer: abs(VELOCITY_CENTERS[layer] - velocity))

def parse_note_token(token: str) -> int:
    match = re.fullmatch(r"(Cs|Ds|Fs|Gs|As|[A-G])(-?\d+)", token, re.IGNORECASE)
    if not match:
        raise ValueError(f"cannot read note name from {token!r}")
    name = match.group(1)
    name = name[0].upper() + name[1:].lower()
    return (int(match.group(2)) + 1) * 12 + NOTE_PC[name]

def infer_mapping(path: Path):
    try:
        # The source parser uses the Meta Piano .wav naming convention;
        # normalize the extension so the same stem also works for .aif/.aiff.
        midi, layer = analysis.parse_filename(path.stem + ".wav")
        return midi, velocity_from_layer(layer)
    except ValueError:
        pass
    stem = path.stem
    match = re.fullmatch(r"(.+?)[._-](v|vel|layer)(\d+)", stem, re.IGNORECASE)
    if match:
        left, kind, raw_value = match.groups()
        try:
            midi = int(left) if left.isdigit() else parse_note_token(left)
            value = int(raw_value)
            velocity = velocity_from_layer(value) if kind.lower() == "layer" else normalize_velocity(value)
            return midi, velocity
        except ValueError:
            pass
    match = re.fullmatch(r"(?:midi)?(\d+)[._-](v|vel|layer)(\d+)", stem, re.IGNORECASE)
    if match:
        raw_midi, kind, raw_value = match.groups()
        value = int(raw_value)
        velocity = velocity_from_layer(value) if kind.lower() == "layer" else normalize_velocity(value)
        return int(raw_midi), velocity
    raise ValueError(
        f"{path.name}: cannot infer key/velocity; provide mapping CSV "
        "with columns file,midi,velocity"
    )

def load_mapping(root: Path, mapping_file: Optional[Path]):
    if mapping_file is None:
        return None
    result = {}
    with mapping_file.open("r", encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        required = {"file", "midi"}
        if (not reader.fieldnames or not required.issubset(set(reader.fieldnames)) or
                not ({"velocity", "layer"} & set(reader.fieldnames))):
            raise ValueError(
                "mapping CSV requires file,midi and either velocity or layer"
            )
        for row in reader:
            source_name = (row.get("file") or "").strip()
            if not source_name:
                continue
            source = Path(source_name)
            if source.is_absolute():
                try:
                    key = str(source.resolve().relative_to(root.resolve())).lower()
                except ValueError as exc:
                    raise ValueError(f"mapping file path is outside input folder: {source}") from exc
            else:
                key = str(source).replace("\\", "/").lower()
            midi = int(row["midi"])
            raw_velocity = (row.get("velocity") or "").strip()
            if raw_velocity:
                velocity = normalize_velocity(int(raw_velocity))
            else:
                velocity = velocity_from_layer(int(row["layer"]))
            if not 21 <= midi <= 108:
                raise ValueError(f"MIDI out of range in mapping CSV: {midi}")
            if key in result:
                raise ValueError(f"duplicate mapping entry: {source_name}")
            result[key] = (midi, velocity)
    return result

def discover_profiles(root: Path, mapping_file: Optional[Path]):
    mapping = load_mapping(root, mapping_file)
    profiles = []
    errors = []
    for path in sorted(p for p in root.rglob("*") if p.is_file() and p.suffix.lower() in SUPPORTED):
        relative = str(path.resolve().relative_to(root.resolve())).replace("\\", "/")
        try:
            key = relative.lower()
            if mapping is not None:
                assigned = mapping.get(key) or mapping.get(path.name.lower())
                if assigned is None:
                    continue
                midi, velocity = assigned
            else:
                midi, velocity = infer_mapping(path)
            profiles.append((path, midi, velocity))
        except Exception as exc:
            errors.append(str(exc))
    if errors:
        raise ValueError("\n".join(errors[:30]))
    if not profiles:
        raise ValueError("no mapped WAV/AIFF profiles found in the selected folder")
    keys = [(midi, velocity) for _, midi, velocity in profiles]
    if len(keys) != len(set(keys)):
        raise ValueError("more than one note recording maps to the same MIDI/velocity profile")
    return profiles

def measure_folder(input_dir: Path, output: Path, preset_name: str,
                   mapping_file: Optional[Path], body_modes_file: Optional[Path],
                   manifest_file: Optional[Path] = None):
    root = input_dir.resolve()
    if manifest_file is not None:
        if mapping_file is not None:
            raise ValueError("use either --manifest or --mapping, not both")
        from measurement_engine.library import measure_library_manifest
        return measure_library_manifest(
            root, manifest_file, output, preset_name, body_modes_file
        )
    profiles = discover_profiles(root, mapping_file)
    measurements = []
    failures = []
    source_hashes = {}
    for path, midi, velocity in profiles:
        try:
            payload = path.read_bytes()
            layer = nearest_legacy_layer(velocity)
            canonical = canonical_filename(midi, layer)
            item = analysis.analyze_wav(canonical, payload, strict_format=False)
            item["midi"] = midi
            item["layer"] = layer
            item["velocity"] = velocity
            item["file"] = str(path.relative_to(root))
            measurements.append(item)
            source_hashes[item["file"]] = hashlib.sha256(payload).hexdigest()
        except Exception as exc:
            failures.append({"file": str(path), "error": str(exc)})
    if failures:
        raise RuntimeError(json.dumps(failures[:30], ensure_ascii=False, indent=2))

    body_metadata = None
    if body_modes_file and body_modes_file.is_file():
        body_metadata = json.loads(body_modes_file.read_text(encoding="utf-8"))
    report = write_preset(measurements, output, preset_name, body_metadata)
    # Presets may be shared with other machines; keep local absolute paths
    # out of the sidecar while preserving the useful source filenames/hashes.
    report["input_folder_name"] = root.name
    report["mapping_csv"] = mapping_file.name if mapping_file else None
    report["source_sha256"] = source_hashes
    report_path = output.with_suffix(output.suffix + ".json")
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2),
                            encoding="utf-8")
    return report

def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Measure authorized WAV/AIFF audio into a PURE PIANO tone preset")
    parser.add_argument("--input-dir", type=Path, required=True)
    parser.add_argument("--mapping", type=Path)
    parser.add_argument("--kontakt-map", type=Path, help="KSP-exported PURE PIANO Kontakt zone map (.nka)")
    parser.add_argument(
        "--manifest", type=Path,
        help="JSON library manifest for note, event, and microphone captures",
    )
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--name", default="Measured Tone")
    parser.add_argument("--body-modes", type=Path)
    args = parser.parse_args(argv)
    try:
        body_modes = args.body_modes
        if args.kontakt_map is not None:
            if args.mapping is not None or args.manifest is not None:
                raise ValueError("use --kontakt-map by itself; do not combine it with --mapping or --manifest")
            from measurement_engine.kontakt import measure_kontakt_zone_map
            report = measure_kontakt_zone_map(
                args.input_dir, args.kontakt_map, args.output, args.name, body_modes
            )
        else:
            report = measure_folder(args.input_dir, args.output, args.name,
                                    args.mapping, body_modes, args.manifest)
        print(json.dumps(report, ensure_ascii=False, indent=2))
        return 0
    except Exception as exc:
        print(f"Measurement failed: {exc}", file=sys.stderr)
        return 2

if __name__ == "__main__":
    raise SystemExit(main())

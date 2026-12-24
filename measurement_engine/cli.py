"""Command-line worker for the standalone measurement menu.

Input names can use the Meta Piano convention (INSPiano_Vel01_C3_01.wav) or
the user can provide a CSV mapping with columns: file,midi,layer.
The analyzer accepts WAV/AIFF audio that Kontakt has exported/decompressed.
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
        return midi, layer
    except ValueError:
        pass
    stem = path.stem
    match = re.fullmatch(r"(.+?)[._-](?:v|vel|layer)(\d+)", stem, re.IGNORECASE)
    if match:
        left, right = match.groups()
        try:
            midi = int(left) if left.isdigit() else parse_note_token(left)
            return midi, normalize_layer(int(right))
        except ValueError:
            pass
    match = re.fullmatch(r"(?:midi)?(\d+)[._-](?:v|vel|layer)(\d+)", stem, re.IGNORECASE)
    if match:
        return int(match.group(1)), normalize_layer(int(match.group(2)))
    raise ValueError(
        f"{path.name}: cannot infer key/velocity; provide mapping CSV "
        "with columns file,midi,layer"
    )

def load_mapping(root: Path, mapping_file: Optional[Path]):
    if mapping_file is None:
        return None
    result = {}
    with mapping_file.open("r", encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        required = {"file", "midi", "layer"}
        if not reader.fieldnames or not required.issubset(set(reader.fieldnames)):
            raise ValueError("mapping CSV requires columns: file,midi,layer")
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
            layer = normalize_layer(int(row["layer"]))
            if not 21 <= midi <= 108:
                raise ValueError(f"MIDI out of range in mapping CSV: {midi}")
            if key in result:
                raise ValueError(f"duplicate mapping entry: {source_name}")
            result[key] = (midi, layer)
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
                midi, layer = assigned
            else:
                midi, layer = infer_mapping(path)
            profiles.append((path, midi, layer))
        except Exception as exc:
            errors.append(str(exc))
    if errors:
        raise ValueError("\n".join(errors[:30]))
    if not profiles:
        raise ValueError("no mapped WAV/AIFF profiles found in the selected folder")
    keys = [(midi, layer) for _, midi, layer in profiles]
    if len(keys) != len(set(keys)):
        raise ValueError("more than one audio file maps to the same MIDI/layer profile")
    return profiles

def measure_folder(input_dir: Path, output: Path, preset_name: str,
                   mapping_file: Optional[Path], body_modes_file: Optional[Path]):
    root = input_dir.resolve()
    profiles = discover_profiles(root, mapping_file)
    measurements = []
    failures = []
    source_hashes = {}
    for path, midi, layer in profiles:
        try:
            payload = path.read_bytes()
            canonical = canonical_filename(midi, layer)
            item = analysis.analyze_wav(canonical, payload, strict_format=False)
            item["midi"] = midi
            item["layer"] = layer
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
    parser = argparse.ArgumentParser(description="Measure WAV/AIFF audio into a Fmvst tone preset")
    parser.add_argument("--input-dir", type=Path, required=True)
    parser.add_argument("--mapping", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--name", default="Measured Tone")
    parser.add_argument("--body-modes", type=Path)
    args = parser.parse_args(argv)
    try:
        body_modes = args.body_modes
        report = measure_folder(args.input_dir, args.output, args.name,
                                args.mapping, body_modes)
        print(json.dumps(report, ensure_ascii=False, indent=2))
        return 0
    except Exception as exc:
        print(f"Measurement failed: {exc}", file=sys.stderr)
        return 2

if __name__ == "__main__":
    raise SystemExit(main())

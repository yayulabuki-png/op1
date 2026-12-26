"""Command-line worker for the standalone measurement menu.

Input names can use the Meta Piano convention (INSPiano_Vel01_C3_01.wav) or
a user CSV with file,midi and either velocity (1-127) or legacy layer (1-4).
Ordinary lossless-audio folder/manifest measurement uses the supplied audio and mapping; it does not require Kontakt, KSP, an NKA file, or SciPy. The reader also accepts a conservative, explicitly validated subset of NCW files. Static SFZ maps provide key/velocity mapping directly and use the optional SciPy pitch-transform dependency. For Kontakt, it accepts a KSP-exported PURE PIANO .nka zone map; Kontakt zone-map pitch conversion also uses the optional SciPy dependency. NCW decoding is limited to documented, validated block variants and is not an NKI/NKX library parser.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import os
import soundfile as sf
import time
from concurrent.futures import ProcessPoolExecutor, wait, FIRST_COMPLETED
import json
import re
import sys
import tempfile
from pathlib import Path
from typing import Optional, Iterable, Iterator, Callable, Any

# Running this file directly from the packaged measurement_engine folder must
# still resolve sibling project packages such as tools/.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from tools import generate_meta_piano_data as analysis
from measurement_engine.preset import write_preset

SUPPORTED = {
    ".wav", ".wave", ".rf64", ".w64",
    ".aif", ".aiff", ".aifc",
    ".flac", ".caf", ".au", ".ncw",
}
NOTE_PC = {"C": 0, "Cs": 1, "D": 2, "Ds": 3, "E": 4, "F": 5,
           "Fs": 6, "G": 7, "Gs": 8, "A": 9, "As": 10, "B": 11}
NOTE_NAMES = ("C", "Cs", "D", "Ds", "E", "F", "Fs", "G", "Gs", "A", "As", "B")
VELOCITY_CENTERS = {1: 16, 2: 48, 3: 80, 4: 112}


class ProgressReporter:
    """Publish atomic JSON snapshots for the native host progress window."""

    def __init__(self, path: Optional[Path]):
        self.path = path
        self.started = time.perf_counter()
        self.total = 0
        self.completed = 0
        self.successes = 0
        self.failures = 0
        self.current_file = ""
        self.midi = -1
        self.velocity = -1
        self.message = ""
        self.stage = "Starting"
        self.terminal = False
        self.failed = False
        if self.path is not None:
            self._write()

    def _write(self):
        if self.path is None:
            return
        elapsed = max(0.0, time.perf_counter() - self.started)
        remaining = (
            elapsed * (self.total - self.completed) / self.completed
            if self.total > 0 and self.completed > 0 and self.completed < self.total
            else (0.0 if self.total > 0 and self.completed >= self.total else -1.0)
        )
        snapshot = {
            "stage": self.stage,
            "current_file": self.current_file,
            "message": self.message,
            "completed": self.completed,
            "total": self.total,
            "successes": self.successes,
            "failures": self.failures,
            "midi": self.midi,
            "velocity": self.velocity,
            "elapsed_seconds": round(elapsed, 3),
            "remaining_seconds": round(remaining, 3) if remaining >= 0 else -1,
            "terminal": self.terminal,
            "failed": self.failed,
        }
        self.path.parent.mkdir(parents=True, exist_ok=True)
        temporary = self.path.with_suffix(self.path.suffix + ".tmp")
        with temporary.open("w", encoding="utf-8", newline="\\n") as stream:
            json.dump(snapshot, stream, ensure_ascii=False)
            stream.write("\\n")
            stream.flush()
            os.fsync(stream.fileno())
        temporary.replace(self.path)

    def update(self, stage: str, message: str = ""):
        self.stage = stage
        self.message = message
        self._write()

    def begin_profiles(self, total: int):
        self.total = max(0, int(total))
        self.completed = 0
        self.successes = 0
        self.failures = 0
        self.stage = "Analyzing note recordings"
        self.message = f"Prepared {self.total} mapped note/velocity profiles"
        self._write()

    def profile_completed(self, file_name: str, midi: int, velocity: int,
                          succeeded: bool, error: str = ""):
        self.completed += 1
        if succeeded:
            self.successes += 1
        else:
            self.failures += 1
        self.current_file = file_name
        self.midi = int(midi)
        self.velocity = int(velocity)
        self.stage = "Analyzing note recordings"
        self.message = error or (
            f"Completed {self.completed} of {self.total} note profiles"
        )
        self._write()

    def complete(self, message: str = ""):
        self.stage = "Complete"
        self.message = message or "Measured preset and audit report were written"
        self.terminal = True
        self.failed = False
        self._write()

    def fail(self, message: str):
        self.stage = "Failed"
        self.message = message[:1200]
        self.terminal = True
        self.failed = True
        self._write()


def sha256_file(path: Path, chunk_bytes: int = 1024 * 1024) -> str:
    """Hash large sample files incrementally without retaining their bytes."""
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(chunk_bytes), b""):
            digest.update(chunk)
    return digest.hexdigest()


def automatic_worker_count(paths: Iterable[Path], requested: int = 0) -> int:
    """Choose a bounded process count using decoded-audio size and CPU count."""
    if requested < 0:
        raise ValueError("worker count must be zero (automatic) or a positive integer")
    source_paths = list(paths)
    if not source_paths:
        return 1
    if requested > 0:
        return max(1, min(32, requested, len(source_paths)))

    cpu_count = os.cpu_count() or 1
    largest_decoded_bytes = 0
    for path in source_paths:
        try:
            info = sf.info(str(path))
            decoded_bytes = int(info.frames) * int(info.channels) * 8
        except Exception:
            # SoundFile cannot inspect NCW. Read its fixed header to estimate
            # the decoded float64 mapping, otherwise keep the conservative
            # on-disk fallback for files that fail format inspection.
            if path.suffix.lower() == ".ncw":
                try:
                    from tools.ncw_stream import estimate_ncw_decoded_bytes
                    decoded_bytes = estimate_ncw_decoded_bytes(path)
                except Exception:
                    decoded_bytes = path.stat().st_size * 12
            else:
                decoded_bytes = path.stat().st_size * 12
        largest_decoded_bytes = max(largest_decoded_bytes, decoded_bytes)

    # Float64 decode, FFTs, phase searches and trajectories create multiple
    # work arrays. Reserve ten times decoded audio plus 64 MiB/process.
    estimated_bytes_per_worker = max(
        64 * 1024 * 1024,
        largest_decoded_bytes * 10 + 64 * 1024 * 1024,
    )
    memory_limited = max(1, (1024 * 1024 * 1024) // estimated_bytes_per_worker)
    return max(1, min(8, cpu_count, memory_limited, len(source_paths)))


def bounded_process_map(
    worker: Callable[[Any], Any],
    tasks: Iterable[Any],
    max_workers: int,
) -> Iterator[Any]:
    """Process tasks with bounded in-flight jobs to cap RAM on large libraries."""
    iterator = iter(tasks)
    if max_workers <= 1:
        for task in iterator:
            yield worker(task)
        return
    with ProcessPoolExecutor(max_workers=max_workers) as executor:
        pending: dict[Any, int] = {}
        ready: dict[int, Any] = {}
        next_submit = 0
        next_yield = 0
        exhausted = False
        limit = max_workers * 2
        while pending or not exhausted:
            # Count completed-but-not-yet-yielded results too; otherwise one slow
            # early task lets the ready buffer grow with the entire input set.
            while not exhausted and (len(pending) + len(ready)) < limit:
                try:
                    task = next(iterator)
                except StopIteration:
                    exhausted = True
                    break
                pending[executor.submit(worker, task)] = next_submit
                next_submit += 1
            if not pending:
                break
            completed, _ = wait(tuple(pending), return_when=FIRST_COMPLETED)
            for future in completed:
                index = pending.pop(future)
                ready[index] = future.result()
            while next_yield in ready:
                yield ready.pop(next_yield)
                next_yield += 1


def _measure_profile_task(task: tuple) -> dict[str, Any]:
    """Spawn-safe worker: decode one file, analyze it, and return parameters only."""
    path, midi, velocity, relative_name = task[:4]
    include_hash = bool(task[4]) if len(task) > 4 else True
    try:
        path = Path(path)
        layer = nearest_legacy_layer(velocity)
        measured = analysis.analyze_wav(
            canonical_filename(midi, layer), path, strict_format=False,
            include_source_hash=include_hash,
        )
        measured.update({
            "midi": midi,
            "layer": layer,
            "velocity": velocity,
            "file": relative_name,
        })
        return {
            "file": relative_name,
            "measurement": measured,
            "source_sha256": measured.get("sha256") if include_hash else None,
            "error": None,
        }
    except Exception as exc:
        return {"file": relative_name, "measurement": None,
                "source_sha256": None, "error": str(exc)}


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
        raise ValueError("no mapped supported lossless audio profiles found in the selected folder")
    keys = [(midi, velocity) for _, midi, velocity in profiles]
    if len(keys) != len(set(keys)):
        raise ValueError("more than one note recording maps to the same MIDI/velocity profile")
    return profiles

def measure_folder(input_dir: Path, output: Path, preset_name: str,
                   mapping_file: Optional[Path], body_modes_file: Optional[Path],
                   manifest_file: Optional[Path] = None, workers: int = 0,
                   profile_list: Optional[list[tuple[Path, int, int]]] = None,
                   source_metadata: Optional[dict[str, Any]] = None,
                   input_folder_name: Optional[str] = None,
                   progress: Optional[ProgressReporter] = None):
    root = input_dir.resolve()
    if manifest_file is not None:
        if mapping_file is not None:
            raise ValueError("use either --manifest or --mapping, not both")
        from measurement_engine.library import measure_library_manifest
        if progress is not None:
            progress.update("Measuring manifest library",
                            "Analyzing note, event, and microphone captures")
        report = measure_library_manifest(
            root, manifest_file, output, preset_name, body_modes_file,
            workers=workers,
        )
        if progress is not None:
            progress.complete(f"Preset saved: {output}")
        return report

    if profile_list is not None:
        if mapping_file is not None:
            raise ValueError("explicit profiles cannot be combined with a mapping CSV")
        profiles = list(profile_list)
        if not profiles:
            raise ValueError("SFZ map did not produce any measurable profiles")
        keys = [(midi, velocity) for _, midi, velocity in profiles]
        if len(keys) != len(set(keys)):
            raise ValueError("explicit profile list contains duplicate MIDI/velocity pairs")
    else:
        if progress is not None:
            progress.update("Mapping note recordings",
                            "Reading supported audio files and inferring MIDI keys and velocities")
        profiles = discover_profiles(root, mapping_file)
    if progress is not None:
        progress.begin_profiles(len(profiles))
    worker_count = automatic_worker_count((item[0] for item in profiles), workers)
    started = time.perf_counter()
    tasks = (
        (path, midi, velocity,
         path.name if profile_list is not None else
         str(path.relative_to(root)).replace("\\", "/"))
        for path, midi, velocity in profiles
    )
    measurements = []
    failures = []
    source_hashes = {}
    for index, result in enumerate(
        bounded_process_map(_measure_profile_task, tasks, worker_count)
    ):
        profile_path, profile_midi, profile_velocity = profiles[index]
        if result["error"] is not None:
            failures.append({"file": result["file"], "error": result["error"]})
            if progress is not None:
                progress.profile_completed(
                    result["file"], profile_midi, profile_velocity,
                    False, result["error"],
                )
            continue
        measurements.append(result["measurement"])
        source_hashes[result["file"]] = result["source_sha256"]
        if progress is not None:
            progress.profile_completed(
                result["file"], profile_midi, profile_velocity, True,
            )

    if failures:
        error_text = json.dumps(failures[:30], ensure_ascii=False, indent=2)
        if progress is not None:
            progress.fail(error_text)
        raise RuntimeError(error_text)

    if progress is not None:
        progress.update("Writing measured preset",
                        "Serializing the measured parameters and audit report")
    body_metadata = None
    if body_modes_file and body_modes_file.is_file():
        body_metadata = json.loads(body_modes_file.read_text(encoding="utf-8"))
    report = write_preset(measurements, output, preset_name, body_metadata)
    elapsed = max(time.perf_counter() - started, 1e-9)
    report["input_folder_name"] = input_folder_name or root.name
    report["mapping_csv"] = mapping_file.name if mapping_file else None
    report["source_sha256"] = source_hashes
    if source_metadata:
        report.update(source_metadata)
    report["measurement_runtime"] = {
        "elapsed_seconds": round(elapsed, 4),
        "profiles_per_second": round(len(measurements) / elapsed, 3),
        "worker_processes": worker_count,
        "parallel_strategy": "bounded-process-pool" if worker_count > 1 else "serial",
        "in_flight_task_limit": worker_count * 2,
        "source_audio_retained_in_memory": False,
    }
    report_path = output.with_suffix(output.suffix + ".json")
    with report_path.open("w", encoding="utf-8") as report_stream:
        json.dump(report, report_stream, ensure_ascii=False, indent=2)
        report_stream.write("\n")
    if progress is not None:
        progress.complete(f"Preset saved: {output}")
    return report

def discover_single_sfz_map(input_dir: Path) -> Optional[Path]:
    """Return the sole root-level SFZ map, or fail when selection is ambiguous.

    SFZ files carry their own sample/key/velocity mapping. A CSV is therefore
    unnecessary when a library folder contains one main SFZ map. Only inspect
    the selected folder's top level so included/subordinate SFZ files are not
    mistaken for additional main instruments.
    """
    if not input_dir.is_dir():
        return None
    candidates = sorted(
        path for path in input_dir.iterdir()
        if path.is_file() and path.suffix.lower() == ".sfz"
    )
    if len(candidates) > 1:
        names = ", ".join(path.name for path in candidates[:8])
        suffix = " ..." if len(candidates) > 8 else ""
        raise ValueError(
            f"multiple SFZ maps found in {input_dir}: {names}{suffix}; "
            "select the intended map with --sfz-map"
        )
    return candidates[0] if candidates else None


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Measure authorized lossless audio files (including supported NCW variants) into a PURE PIANO tone preset; ordinary folder and manifest modes do not require Kontakt or KSP")
    parser.add_argument("--input-dir", type=Path, required=True)
    parser.add_argument("--mapping", type=Path)
    parser.add_argument("--sfz-map", type=Path, help="SFZ key/velocity mapping file; no CSV mapping is needed")
    parser.add_argument("--kontakt-map", type=Path, help="KSP-exported PURE PIANO Kontakt zone map (.nka)")
    parser.add_argument(
        "--manifest", type=Path,
        help="JSON library manifest for note, event, and microphone captures",
    )
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--name", default="Measured Tone")
    parser.add_argument("--body-modes", type=Path)
    parser.add_argument("--workers", type=int, default=0, help="measurement worker processes (0=automatic, 1=serial)")
    parser.add_argument("--progress-file", type=Path, help="write atomic JSON progress snapshots for the native host UI")
    args = parser.parse_args(argv)
    progress = None
    try:
        progress = ProgressReporter(args.progress_file) if args.progress_file else None
        body_modes = args.body_modes
        if progress is not None:
            progress.update("Scanning library", f"Inspecting {args.input_dir}")
        if args.workers < 0:
            raise ValueError("--workers must be zero (automatic) or a positive integer")
        if all(value is None for value in (
            args.mapping, args.sfz_map, args.kontakt_map, args.manifest
        )):
            args.sfz_map = discover_single_sfz_map(args.input_dir)
        map_count = sum(value is not None for value in (
            args.mapping, args.sfz_map, args.kontakt_map, args.manifest
        ))
        if map_count > 1:
            raise ValueError("choose only one of --mapping, --sfz-map, --kontakt-map or --manifest")
        if args.kontakt_map is not None:
            from measurement_engine.kontakt import measure_kontakt_zone_map
            if progress is not None:
                progress.update("Preparing Kontakt zone map",
                                f"Loading zones from {args.kontakt_map.name}")
            report = measure_kontakt_zone_map(
                args.input_dir, args.kontakt_map, args.output, args.name, body_modes,
                workers=args.workers,
            )
            if progress is not None:
                progress.complete(f"Preset saved: {args.output}")
        elif args.sfz_map is not None:
            from measurement_engine.sfz import prepare_sfz_profiles
            with tempfile.TemporaryDirectory(prefix="pure-piano-sfz-measure-") as temp:
                prepared_root = Path(temp)
                if progress is not None:
                    progress.update("Preparing SFZ zones",
                                    f"Resolving samples and key/velocity ranges from {args.sfz_map.name}")
                profile_list, metadata = prepare_sfz_profiles(
                    args.sfz_map, args.input_dir, prepared_root
                )
                report = measure_folder(
                    prepared_root, args.output, args.name, None, body_modes,
                    workers=args.workers, profile_list=[
                        (path, midi, velocity)
                        for path, midi, velocity in profile_list
                    ],
                    source_metadata=metadata,
                    input_folder_name=args.input_dir.name,
                    progress=progress,
                )
        else:
            report = measure_folder(args.input_dir, args.output, args.name,
                                    args.mapping, body_modes, args.manifest,
                                    workers=args.workers, progress=progress)
        json.dump(report, sys.stdout, ensure_ascii=False, indent=2)
        sys.stdout.write("\n")
        return 0
    except Exception as exc:
        if progress is not None:
            progress.fail(str(exc))
        print(f"Measurement failed: {exc}", file=sys.stderr)
        return 2

if __name__ == "__main__":
    raise SystemExit(main())

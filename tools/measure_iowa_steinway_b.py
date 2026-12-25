#!/usr/bin/env python3
"""Measure the University of Iowa Steinway & Sons Model B recordings.

Only the original Iowa University stereo AIFF recordings are measurement
inputs. The generated .fmpreset stores acoustic model parameters, never PCM.
"""
from __future__ import annotations

import argparse
import csv
import json
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed
from html.parser import HTMLParser
from pathlib import Path
from typing import Iterable

import soundfile as sf

ROOT_URL = "https://theremin.music.uiowa.edu/MISpiano.html"
USER_AGENT = "Fmvst-Piano-measurement/1.0 (offline acoustic analysis)"
NOTE_PC = {"C": 0, "Db": 1, "D": 2, "Eb": 3, "E": 4, "F": 5,
           "Gb": 6, "G": 7, "Ab": 8, "A": 9, "Bb": 10, "B": 11}
SAMPLE_RE = re.compile(
    r"^Piano\.(pp|mf|ff)\.([A-G](?:b|#)?)(-?\d+)\.aiff$",
    re.IGNORECASE,
)
# The Iowa source labels dynamics, not MIDI velocities. These anchors are
# centers of practical velocity bands: pp=1-42, mf=43-84, ff=85-127.
DYNAMIC_VELOCITY = {"pp": 22, "mf": 64, "ff": 106}


class SampleLinkParser(HTMLParser):
    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.links: set[str] = set()

    def handle_starttag(self, tag: str, attrs) -> None:
        if tag.lower() != "a":
            return
        href = dict(attrs).get("href")
        if not href:
            return
        name = Path(urllib.parse.unquote(urllib.parse.urlparse(href).path)).name
        if SAMPLE_RE.fullmatch(name):
            self.links.add(urllib.parse.urljoin(ROOT_URL, urllib.parse.quote(href, safe="/%:?&=+#")))


def request_bytes(url: str, attempts: int = 5) -> bytes:
    for attempt in range(attempts):
        request = urllib.request.Request(
            url, headers={"User-Agent": USER_AGENT, "Accept": "*/*"}
        )
        try:
            with urllib.request.urlopen(request, timeout=90) as response:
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


def midi_from_name(name: str) -> tuple[str, int, int]:
    match = SAMPLE_RE.fullmatch(name)
    if not match:
        raise ValueError(f"not an Iowa Model B note file: {name}")
    dynamic, pitch_name, octave_text = match.groups()
    pitch_name = pitch_name[0].upper() + pitch_name[1:].lower()
    if pitch_name not in NOTE_PC:
        raise ValueError(f"unsupported pitch spelling in {name}")
    midi = (int(octave_text) + 1) * 12 + NOTE_PC[pitch_name]
    if not 21 <= midi <= 108:
        raise ValueError(f"MIDI note outside supported piano range: {name} ({midi})")
    dynamic = dynamic.lower()
    return dynamic, midi, DYNAMIC_VELOCITY[dynamic]


def collect_links() -> list[str]:
    page = request_bytes(ROOT_URL).decode("utf-8", errors="replace")
    parser = SampleLinkParser()
    parser.feed(page)
    links = sorted(parser.links, key=lambda value: Path(
        urllib.parse.unquote(urllib.parse.urlparse(value).path)).name.lower())
    if len(links) < 250:
        raise RuntimeError(
            f"University of Iowa page yielded only {len(links)} matching piano recordings; "
            "refusing to create a partial preset."
        )
    counts = {"pp": 0, "mf": 0, "ff": 0}
    for url in links:
        dynamic, _, _ = midi_from_name(Path(
            urllib.parse.unquote(urllib.parse.urlparse(url).path)).name)
        counts[dynamic] += 1
    if any(count < 80 for count in counts.values()):
        raise RuntimeError(f"incomplete dynamic layer coverage on the Iowa page: {counts}")
    return links


def download_one(url: str, destination: Path) -> tuple[str, int]:
    name = Path(urllib.parse.unquote(urllib.parse.urlparse(url).path)).name
    output = destination / name
    if output.is_file() and output.stat().st_size > 4096:
        return name, output.stat().st_size
    payload = request_bytes(url)
    output.write_bytes(payload)
    if len(payload) < 4096:
        output.unlink(missing_ok=True)
        raise RuntimeError(f"unexpectedly small audio file: {name} ({len(payload)} bytes)")
    return name, len(payload)


def build_mapping(files: Iterable[Path], output_csv: Path) -> dict[str, int]:
    counts = {"pp": 0, "mf": 0, "ff": 0}
    with output_csv.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["file", "midi", "velocity"])
        for path in sorted(files):
            dynamic, midi, velocity = midi_from_name(path.name)
            info = sf.info(str(path))
            if info.samplerate != 44100 or info.channels != 2:
                raise RuntimeError(
                    f"{path.name}: expected original 44.1 kHz stereo, got "
                    f"{info.samplerate} Hz / {info.channels} channels"
                )
            if info.subtype != "PCM_16":
                raise RuntimeError(
                    f"{path.name}: expected 16-bit source, got {info.subtype}"
                )
            writer.writerow([path.name, midi, velocity])
            counts[dynamic] += 1
    return counts


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, default=Path("build/iowa-steinway-b"))
    parser.add_argument(
        "--output", type=Path,
        default=Path("build/Preset 2 - Iowa Steinway Model B.fmpreset"),
    )
    args = parser.parse_args()

    work_dir = args.work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    args.output.parent.mkdir(parents=True, exist_ok=True)

    print("Reading official University of Iowa piano sample catalog...", flush=True)
    links = collect_links()
    print(f"Found {len(links)} original AIFF recordings; downloading with 4 workers.", flush=True)

    downloaded = []
    errors = []
    with ThreadPoolExecutor(max_workers=4) as pool:
        futures = {
            pool.submit(download_one, url, work_dir): url for url in links
        }
        for future in as_completed(futures):
            try:
                result = future.result()
                downloaded.append(work_dir / result[0])
                print(f"Downloaded {result[0]} ({result[1]} bytes)", flush=True)
            except Exception as exc:
                errors.append(str(exc))
    if errors:
        raise RuntimeError(
            f"{len(errors)} of {len(links)} downloads failed; no partial preset will be written:\n"
            + "\n".join(errors[:20])
        )

    mapping_csv = work_dir / "mapping.csv"
    dynamic_counts = build_mapping(downloaded, mapping_csv)
    if len(downloaded) != len(links):
        raise RuntimeError("download count does not match source catalog")
    print(f"Validated original PCM_16 44.1 kHz stereo source files: {dynamic_counts}", flush=True)

    # Reuse the shared parametric analyzer and standard v3 .fmpreset writer.
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
    from measurement_engine.cli import measure_folder

    report = measure_folder(
        input_dir=work_dir,
        output=args.output.resolve(),
        preset_name="Preset 2 - University of Iowa Steinway & Sons Model B",
        mapping_file=mapping_csv,
        body_modes_file=None,
    )
    report["source_library"] = {
        "institution": "University of Iowa Electronic Music Studios",
        "instrument": "Steinway & Sons Model B",
        "performer": "Evan Mazunik",
        "recording_date": "2001-11-05 and 2001-11-27",
        "microphones": "Neumann KM 84 stereo pair",
        "source_format": "16-bit PCM AIFF, 44.1 kHz, stereo",
        "official_catalog": ROOT_URL,
        "dynamic_source_counts": dynamic_counts,
        "dynamic_to_velocity_anchor": DYNAMIC_VELOCITY,
        "velocity_mapping_note": (
            "The source identifies pp/mf/ff but supplies no MIDI velocity metadata. "
            "For this preset the nominal bands 1-42, 43-84, and 85-127 are represented "
            "by center velocities 22, 64, and 106."
        ),
        "contains_source_pcm": False,
    }
    report_path = args.output.resolve().with_suffix(args.output.suffix + ".json")
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps({
        "preset_file": str(args.output.resolve()),
        "preset_bytes": args.output.resolve().stat().st_size,
        "source_files": len(downloaded),
        "dynamic_source_counts": dynamic_counts,
        "key_coverage_count": report["key_coverage_count"],
        "key_coverage_percent": report["key_coverage_percent"],
        "velocity_values_covered": report["velocity_values_covered"],
        "sha256": report["sha256"],
        "contains_pcm_audio": report["contains_pcm_audio"],
        "measurement_quality": report["measurement_quality"],
    }, ensure_ascii=False, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

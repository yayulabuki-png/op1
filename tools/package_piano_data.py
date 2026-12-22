#!/usr/bin/env python3
"""Compress generated measurement data and emit Git-friendly Base64 chunks."""
from pathlib import Path
import base64
import zipfile

ROOT = Path(__file__).resolve().parents[1]
DATA_DIR = ROOT / "src" / "data"
ENCODED_DIR = DATA_DIR / "encoded"
ARCHIVE = DATA_DIR / "PianoData.zip"
CHUNK_SIZE = 9000

header = DATA_DIR / "PianoData.h"
parts = sorted(DATA_DIR.glob("PianoData.part*.inc"))
if not header.is_file() or not parts:
    raise SystemExit("PianoData.h or generated include fragments are missing; run analyze_piano.py first")

with zipfile.ZipFile(ARCHIVE, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
    archive.write(header, arcname=header.name)
    for part in parts:
        archive.write(part, arcname=part.name)

encoded = base64.b64encode(ARCHIVE.read_bytes()).decode("ascii")
ENCODED_DIR.mkdir(parents=True, exist_ok=True)
for stale in ENCODED_DIR.glob("PianoData.zip.*.b64"):
    stale.unlink()
for index, start in enumerate(range(0, len(encoded), CHUNK_SIZE)):
    (ENCODED_DIR / f"PianoData.zip.{index:02d}.b64").write_text(
        encoded[start:start + CHUNK_SIZE] + "\n", encoding="ascii"
    )
print(f"wrote {len(encoded)} Base64 characters in {len(list(ENCODED_DIR.glob('*.b64')))} chunks")

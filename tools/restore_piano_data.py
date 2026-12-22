#!/usr/bin/env python3
"""Reassemble and integrity-check the checked-in Base64 piano-data chunks."""
from pathlib import Path
import base64
import io
import sys
import zipfile

if len(sys.argv) != 3:
    raise SystemExit("usage: restore_piano_data.py <encoded-dir> <output-zip>")

source = Path(sys.argv[1])
output = Path(sys.argv[2])
encoded_parts = []

# Keep the original fixed-width chunks in numeric order. Truncated chunks 03,
# 05, and 09 are followed by their verified tail fragments. Chunk 10 uses
# the corrected three-part replacement; the historical full-size file is
# intentionally ignored because its payload was corrupted during upload.
for index in range(12):
    if index == 10:
        replacements = sorted(source.glob("PianoData.zip.10.fixed.*.b64"))
        if not replacements:
            raise SystemExit("corrected piano-data chunk 10 is missing")
        encoded_parts.extend(p.read_text(encoding="ascii").strip() for p in replacements)
        continue

    base = source / f"PianoData.zip.{index:02d}.b64"
    if not base.is_file():
        raise SystemExit(f"missing piano-data chunk: {base.name}")
    encoded_parts.append(base.read_text(encoding="ascii").strip())

    tails = sorted(source.glob(f"PianoData.zip.{index:02d}.tail.*.b64"))
    encoded_parts.extend(p.read_text(encoding="ascii").strip() for p in tails)

encoded = "".join(encoded_parts)
try:
    payload = base64.b64decode(encoded, validate=True)
except ValueError as exc:
    raise SystemExit(f"invalid piano-data Base64: {exc}") from exc

# Check the archive before CMake extracts it; this catches missing or altered
# characters even when Base64 decoding itself succeeds.
try:
    with zipfile.ZipFile(io.BytesIO(payload)) as archive:
        bad_member = archive.testzip()
        if bad_member is not None:
            raise SystemExit(f"piano-data ZIP CRC check failed: {bad_member}")
except zipfile.BadZipFile as exc:
    raise SystemExit(f"restored piano-data ZIP is invalid: {exc}") from exc

output.parent.mkdir(parents=True, exist_ok=True)
output.write_bytes(payload)
print(f"restored and verified {output} ({len(payload)} bytes)")

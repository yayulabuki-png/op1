#!/usr/bin/env python3
"""Reassemble the checked-in Base64 chunks into a ZIP archive."""
from pathlib import Path
import base64
import sys

if len(sys.argv) != 3:
    raise SystemExit("usage: restore_piano_data.py <encoded-dir> <output-zip>")
source = Path(sys.argv[1])
output = Path(sys.argv[2])
chunks = sorted(source.glob("PianoData.zip.*.b64"))
if not chunks:
    raise SystemExit(f"no piano-data chunks found in {source}")
encoded = "".join(path.read_text(encoding="ascii").strip() for path in chunks)
try:
    payload = base64.b64decode(encoded, validate=True)
except ValueError as exc:
    raise SystemExit(f"invalid piano-data Base64: {exc}") from exc
output.parent.mkdir(parents=True, exist_ok=True)
output.write_bytes(payload)
print(f"restored {output} ({len(payload)} bytes)")

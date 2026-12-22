#!/usr/bin/env python3
"""Reassemble and integrity-check the checked-in piano measurement archive."""
from __future__ import annotations
from pathlib import Path
import base64
import binascii
import io
import sys
import zipfile


def legacy_chunks(source: Path) -> list[str]:
    """Read the one-time import layout used before a chunk manifest existed."""
    pieces: list[str] = []
    for index in range(12):
        if index == 10:
            replacements = sorted(source.glob("PianoData.zip.10.fixed.*.b64"))
            if not replacements:
                raise SystemExit("corrected legacy piano-data chunk 10 is missing")
            pieces.extend(path.read_text(encoding="ascii").strip() for path in replacements)
            continue

        base = source / f"PianoData.zip.{index:02d}.b64"
        if not base.is_file():
            raise SystemExit(f"missing legacy piano-data chunk: {base.name}")
        pieces.append(base.read_text(encoding="ascii").strip())

        tails = sorted(source.glob(f"PianoData.zip.{index:02d}.tail.*.b64"))
        pieces.extend(path.read_text(encoding="ascii").strip() for path in tails)
    return pieces


def manifest_chunks(source: Path) -> list[str]:
    manifest = source / "manifest.txt"
    names = [
        line.strip()
        for line in manifest.read_text(encoding="ascii").splitlines()
        if line.strip()
    ]
    if not names:
        raise SystemExit("piano-data manifest is empty")

    pieces: list[str] = []
    for name in names:
        # Only accept file names, not paths, to prevent traversal outside source.
        if Path(name).name != name or not name.endswith(".b64"):
            raise SystemExit(f"invalid chunk entry in piano-data manifest: {name!r}")
        chunk = source / name
        if not chunk.is_file():
            raise SystemExit(f"manifest chunk is missing: {name}")
        pieces.append(chunk.read_text(encoding="ascii").strip())
    return pieces


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("usage: restore_piano_data.py <encoded-dir> <output-zip>")

    source = Path(sys.argv[1])
    output = Path(sys.argv[2])
    manifest = source / "manifest.txt"
    encoded_parts = manifest_chunks(source) if manifest.is_file() else legacy_chunks(source)

    try:
        payload = base64.b64decode("".join(encoded_parts), validate=True)
    except (ValueError, binascii.Error) as exc:
        raise SystemExit(f"invalid piano-data Base64: {exc}") from exc

    # Check the archive before CMake extracts it. This detects corrupted or
    # incomplete chunks even when Base64 decoding itself succeeds.
    try:
        with zipfile.ZipFile(io.BytesIO(payload)) as archive:
            bad_member = archive.testzip()
            if bad_member is not None:
                raise SystemExit(f"piano-data ZIP CRC check failed: {bad_member}")
            members = set(archive.namelist())
            if "PianoData.h" not in members:
                raise SystemExit("piano-data ZIP does not contain PianoData.h")
            if not any(
                name.startswith("PianoData.part") and name.endswith(".inc")
                for name in members
            ):
                raise SystemExit("piano-data ZIP does not contain generated include fragments")
    except zipfile.BadZipFile as exc:
        raise SystemExit(f"restored piano-data ZIP is invalid: {exc}") from exc

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(payload)
    print(f"restored and verified {output} ({len(payload)} bytes)")


if __name__ == "__main__":
    main()

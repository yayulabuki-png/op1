#!/usr/bin/env python3
"""Exercise manifest-based piano-data restore using a temporary test archive."""
from pathlib import Path
import base64
import io
import subprocess
import sys
import tempfile
import zipfile


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_restore_piano_data.py <restore-script>")

    restore_script = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="fmvst-restore-test-") as temp:
        root = Path(temp)
        encoded_dir = root / "encoded"
        encoded_dir.mkdir()
        output = root / "out" / "PianoData.zip"

        buffer = io.BytesIO()
        with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("PianoData.h", "#pragma once\n")
            archive.writestr("PianoData.part00.inc", "{}\n")
        payload = buffer.getvalue()
        encoded = base64.b64encode(payload).decode("ascii")

        names = []
        chunk_size = 37
        for index, start in enumerate(range(0, len(encoded), chunk_size)):
            name = f"PianoData.zip.{index:03d}.b64"
            (encoded_dir / name).write_text(
                encoded[start:start + chunk_size] + "\n", encoding="ascii"
            )
            names.append(name)
        (encoded_dir / "manifest.txt").write_text(
            "\n".join(names) + "\n", encoding="ascii"
        )

        result = subprocess.run(
            [sys.executable, str(restore_script), str(encoded_dir), str(output)],
            text=True,
            capture_output=True,
            check=False,
        )
        if result.returncode != 0:
            raise SystemExit(f"restore script failed:\n{result.stdout}\n{result.stderr}")
        if output.read_bytes() != payload:
            raise SystemExit("restored ZIP does not match the source payload")

        with zipfile.ZipFile(output) as archive:
            if archive.testzip() is not None:
                raise SystemExit("restored test ZIP failed its CRC check")

    print("piano-data manifest restore test passed")


if __name__ == "__main__":
    main()

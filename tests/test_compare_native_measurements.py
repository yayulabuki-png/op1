"""Regression tests for the native/Python measurement comparison contract."""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

# Make the repository root importable when this file is run directly or by
# unittest discovery with tests/ as the start directory.
ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tools import compare_native_measurements as comparison


class VelocityLayerMappingTests(unittest.TestCase):
    def test_all_meta_piano_layers_map_to_native_midpoint_velocities(self):
        self.assertEqual(
            [comparison.native_velocity_from_reference_layer(layer) for layer in range(1, 5)],
            [16, 48, 80, 112],
        )

    def test_invalid_reference_layers_are_rejected(self):
        for invalid in (0, 5, -1, 1.0, "1", True, None):
            with self.subTest(layer=invalid):
                with self.assertRaises(ValueError):
                    comparison.native_velocity_from_reference_layer(invalid)


class SelectedCorpusComparisonTests(unittest.TestCase):
    def test_reference_layer_matches_native_velocity_and_source_hash(self):
        source_name = "representative-note.wav"
        source_hash = hashlib.sha256(b"authorized test audio identity").hexdigest()

        reference_profile = {
            "file": source_name,
            "midi": 60,
            "velocity_layer": 2,
            "sha256": source_hash,
            "sample_rate": 48000,
            "channels": 2,
            "partials": [],
            "partial_decay_fit_points": [],
            "partial_decay_t20_fitted": [],
        }
        native_profile = {
            "midi": 60,
            "velocity": 48,
            "sample_rate_hz": 48000,
            "channels": 2,
            "partials": [],
        }
        for field in comparison.SCALAR_FIELDS:
            value = 0.5
            reference_profile[field] = value
            native_profile[field] = value
        for field in comparison.ARRAY_FIELDS:
            values = [0.25, 0.75]
            reference_profile[field] = values
            native_profile[field] = values

        reference = {"source_release": "test", "samples": [reference_profile]}
        native = {
            "format_version": 3,
            "detailed_analysis_schema_version": 1,
            "measurement_quality": {"profiles": [native_profile]},
            "source_sha256": {source_name: source_hash},
        }

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            reference_path = root / "reference.json"
            native_path = root / "native.json"
            report_path = root / "report.json"
            reference_path.write_text(json.dumps(reference), encoding="utf-8")
            native_path.write_text(json.dumps(native), encoding="utf-8")

            arguments = [
                "compare_native_measurements.py",
                "--reference", str(reference_path),
                "--native-audit", str(native_path),
                "--report", str(report_path),
                "--selected-midi", "60",
                "--selected-layers", "2",
                "--expected-profiles", "1",
            ]
            with patch.object(sys, "argv", arguments):
                with contextlib.redirect_stdout(open(Path(directory) / "stdout.txt", "w", encoding="utf-8")):
                    exit_code = comparison.main()

            report = json.loads(report_path.read_text(encoding="utf-8"))

        self.assertEqual(exit_code, 0)
        self.assertEqual(report["coverage"]["compared_profiles"], 1)
        self.assertEqual(report["coverage"]["matched_source_hashes"], 1)
        self.assertEqual(report["coverage"]["missing_reference_profiles"], [])
        self.assertEqual(report["coverage"]["missing_native_profiles"], [])
        self.assertEqual(report["coverage"]["unexpected_native_profiles"], [])
        self.assertEqual(
            report["acceptance"]["structural_and_source_integrity"], "pass"
        )
        self.assertEqual(
            report["acceptance"]["acoustic_parity"],
            "not_evaluated_without_approved_tolerances",
        )


if __name__ == "__main__":
    unittest.main()

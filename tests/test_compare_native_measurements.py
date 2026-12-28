"""Regression tests for the native/Python measurement comparison contract."""
from __future__ import annotations

import contextlib
import hashlib
import io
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


    def test_body_mode_contributor_cohort_is_hash_checked_and_compared_separately(self):
        def make_reference_profile(midi, layer, file_name, source_hash):
            return {
                "file": file_name,
                "midi": midi,
                "velocity_layer": layer,
                "sha256": source_hash,
            }

        selected_hash = hashlib.sha256(b"selected source audio").hexdigest()
        contributor_profiles = []
        contributor_native = []
        source_hashes = {"selected.wav": selected_hash}
        for layer in (2, 3, 4):
            velocity = comparison.native_velocity_from_reference_layer(layer)
            file_name = f"body-{layer}.wav"
            source_hash = hashlib.sha256(file_name.encode("ascii")).hexdigest()
            contributor_profiles.append(
                make_reference_profile(61, layer, file_name, source_hash)
            )
            contributor_native.append({"midi": 61, "velocity": velocity})
            source_hashes[file_name] = source_hash

        reference_profile = make_reference_profile(
            60, 2, "selected.wav", selected_hash
        )
        reference_profile.update({
            "sample_rate": 48000,
            "channels": 2,
            "partials": [],
            "partial_decay_fit_points": [],
            "partial_decay_t20_fitted": [],
            "body_mode_excitation": [0.2, 0.4],
            "body_mode_stereo_balance": [-0.1, 0.3],
        })
        for field in comparison.SCALAR_FIELDS:
            reference_profile[field] = 0.5
        for field in comparison.ARRAY_FIELDS:
            reference_profile[field] = [0.25, 0.75]

        native_profile = {
            "midi": 60,
            "velocity": 48,
            "sample_rate_hz": 48000,
            "channels": 2,
            "partials": [],
            "body_mode_excitation": [0.2, 0.4],
            "body_mode_stereo_balance": [-0.1, 0.3],
        }
        for field in comparison.SCALAR_FIELDS:
            native_profile[field] = 0.5
        for field in comparison.ARRAY_FIELDS:
            native_profile[field] = [0.25, 0.75]

        reference = {
            "source_release": "test",
            "source_zip_sha256": "test-source-archive",
            "samples": [
                reference_profile,
                *contributor_profiles,
                make_reference_profile(
                    62, 1, "not-in-native.wav",
                    hashlib.sha256(b"not included in this native subset").hexdigest(),
                ),
            ],
        }
        native = {
            "format_version": 3,
            "detailed_analysis_schema_version": 1,
            "measurement_quality": {
                "profiles": [native_profile, *contributor_native]
            },
            "source_sha256": source_hashes,
            "body_mode_hz": [80.0, 500.0],
            # A subset cannot be compared with the full-corpus decay median.
            "body_mode_tau_s": [0.20, 0.15],
        }
        provenance = {
            "source_release": "test",
            "source_zip_sha256": "test-source-archive",
            "body_modes_hz": [80.0, 500.0],
            "body_mode_tau_s": [0.30, 0.25],
        }

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            reference_path = root / "reference.json"
            native_path = root / "native.json"
            provenance_path = root / "provenance.json"
            report_path = root / "report.json"
            reference_path.write_text(json.dumps(reference), encoding="utf-8")
            native_path.write_text(json.dumps(native), encoding="utf-8")
            provenance_path.write_text(json.dumps(provenance), encoding="utf-8")

            arguments = [
                "compare_native_measurements.py",
                "--reference", str(reference_path),
                "--native-audit", str(native_path),
                "--reference-provenance", str(provenance_path),
                "--report", str(report_path),
                "--selected-midi", "60",
                "--selected-layers", "2",
                "--body-mode-contributor-midi", "61",
                "--body-mode-contributor-layers", "2,3,4",
                "--expected-profiles", "1",
            ]
            with patch.object(sys, "argv", arguments):
                with contextlib.redirect_stdout(io.StringIO()):
                    exit_code = comparison.main()

            report = json.loads(report_path.read_text(encoding="utf-8"))

        self.assertEqual(exit_code, 0)
        self.assertEqual(report["coverage"]["compared_profiles"], 1)
        self.assertEqual(report["coverage"]["native_profiles_received"], 4)
        self.assertEqual(report["coverage"]["expected_native_profiles"], 4)
        self.assertEqual(report["coverage"]["matched_source_hashes"], 1)
        self.assertEqual(
            report["coverage"]["matched_body_mode_contributor_source_hashes"], 3
        )
        self.assertEqual(report["coverage"]["missing_body_mode_native_profiles"], [])
        self.assertEqual(
            report["body_mode_bank"]["frequency_axis_matches_within_0_001_hz"],
            True,
        )
        self.assertEqual(
            report["body_mode_bank"]["per_profile_body_arrays_compared"], True
        )
        self.assertEqual(
            report["body_mode_bank"]["body_mode_selection_population_matches"],
            True,
        )
        self.assertEqual(
            report["body_mode_bank"]["decay_tau_comparable_to_full_reference_corpus"],
            False,
        )
        self.assertIsNone(report["body_mode_bank"]["decay_tau_error_seconds"])
        self.assertEqual(report["structure_errors"], [])
        self.assertEqual(report["exact_mismatches"], [])
        self.assertEqual(
            report["acceptance"]["structural_and_source_integrity"], "pass"
        )

class ToleranceCoverageTests(unittest.TestCase):
    def test_field_level_tolerance_keys_normalize_profiles_and_array_indices(self):
        self.assertEqual(
            comparison.tolerance_field_key(
                "MIDI 60/velocity 48.partials[12].amplitude[7]"
            ),
            "partials[].amplitude[]",
        )
        self.assertEqual(
            comparison.tolerance_field_key(
                "MIDI 72/velocity 112.envelope_rms_relative_to_sample_rms[3]"
            ),
            "envelope_rms_relative_to_sample_rms[]",
        )

    def test_missing_and_unknown_tolerances_fail_closed(self):
        measured = comparison.Comparison({
            "sample_rms": 1.0e-9,
            "typo_field": 0.0,
        })
        measured.errors["sample_rms"].append(0.0)
        measured.errors[
            "MIDI 60/velocity 48.envelope_rms_relative_to_sample_rms[0]"
        ].append(0.0)

        report = comparison.summarize(measured)

        self.assertFalse(report["tolerances_evaluated"])
        self.assertFalse(report["numeric_tolerances_pass"])
        self.assertEqual(
            report["missing_tolerance_fields"],
            ["envelope_rms_relative_to_sample_rms[]"],
        )
        self.assertEqual(report["unknown_tolerance_fields"], ["typo_field"])

    def test_complete_field_tolerance_coverage_gates_every_value(self):
        measured = comparison.Comparison({
            "sample_rms": 1.0e-9,
            "envelope_rms_relative_to_sample_rms[]": 2.0e-9,
        })
        measured.errors["sample_rms"].append(5.0e-10)
        measured.errors[
            "MIDI 60/velocity 48.envelope_rms_relative_to_sample_rms[0]"
        ].append(2.0e-9)

        report = comparison.summarize(measured)

        self.assertTrue(report["tolerances_evaluated"])
        self.assertTrue(report["numeric_tolerances_pass"])
        self.assertEqual(report["missing_tolerance_fields"], [])
        self.assertEqual(report["unknown_tolerance_fields"], [])

        measured.errors[
            "MIDI 60/velocity 48.envelope_rms_relative_to_sample_rms[0]"
        ].append(2.1e-9)
        failed = comparison.summarize(measured)
        self.assertFalse(failed["numeric_tolerances_pass"])

    def test_approved_policy_has_complete_finite_nonnegative_field_limits(self):
        policy_path = ROOT / "tests" / "fixtures" / (
            "native_measurement_acoustic_tolerances_meta_piano_v1.0.1.json"
        )
        policy = comparison.load_json(policy_path)
        limits = policy["max_abs_error"]
        self.assertEqual(policy["approval"]["status"], "approved")
        baseline = policy["approval"]["baseline_evaluation"]
        self.assertEqual(baseline["workflow_run"], 52097130101)
        self.assertEqual(baseline["profiles_compared"], 352)
        self.assertEqual(baseline["source_sha256_matches"], 352)
        self.assertEqual(baseline["normalized_tolerance_fields"], len(limits))
        self.assertEqual(baseline["missing_tolerance_fields"], 0)
        self.assertEqual(baseline["unknown_tolerance_fields"], 0)
        self.assertEqual(baseline["tolerance_breaches"], 0)
        self.assertEqual(baseline["structural_errors"], 0)
        self.assertEqual(baseline["exact_mismatches"], 0)
        self.assertGreaterEqual(len(limits), 30)
        for field, tolerance in limits.items():
            with self.subTest(field=field):
                self.assertTrue(field)
                self.assertTrue(comparison.finite_number(tolerance))
                self.assertGreaterEqual(float(tolerance), 0.0)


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
                with contextlib.redirect_stdout(io.StringIO()):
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


class FullCorpusComparisonTests(unittest.TestCase):
    def test_full_corpus_requires_every_profile_hash_and_compares_body_decay(self):
        reference_profiles = []
        native_profiles = []
        source_hashes = {}
        for midi, layer in ((60, 1), (61, 2)):
            file_name = f"full-{midi}-layer-{layer}.wav"
            source_hash = hashlib.sha256(file_name.encode("ascii")).hexdigest()
            source_hashes[file_name] = source_hash
            reference_profile = {
                "file": file_name,
                "midi": midi,
                "velocity_layer": layer,
                "sha256": source_hash,
                "sample_rate": 48000,
                "channels": 2,
                "partials": [],
                "partial_decay_fit_points": [],
                "partial_decay_t20_fitted": [],
                "body_mode_excitation": [0.2, 0.4],
                "body_mode_stereo_balance": [-0.1, 0.3],
            }
            native_profile = {
                "midi": midi,
                "velocity": comparison.native_velocity_from_reference_layer(layer),
                "sample_rate_hz": 48000,
                "channels": 2,
                "partials": [],
                "body_mode_excitation": [0.2, 0.4],
                "body_mode_stereo_balance": [-0.1, 0.3],
            }
            for field in comparison.SCALAR_FIELDS:
                reference_profile[field] = 0.5
                native_profile[field] = 0.5
            for field in comparison.ARRAY_FIELDS:
                reference_profile[field] = [0.25, 0.75]
                native_profile[field] = [0.25, 0.75]
            reference_profiles.append(reference_profile)
            native_profiles.append(native_profile)

        reference = {
            "source_release": "test",
            "source_zip_sha256": "pinned-source-archive",
            "samples": reference_profiles,
        }
        native = {
            "format_version": 3,
            "detailed_analysis_schema_version": 1,
            "measurement_quality": {"profiles": native_profiles},
            "source_sha256": source_hashes,
            "body_mode_hz": [80.0, 500.0],
            "body_mode_tau_s": [0.31, 0.20],
        }
        provenance = {
            "source_release": "test",
            "source_zip_sha256": "pinned-source-archive",
            "body_modes_hz": [80.0, 500.0],
            "body_mode_tau_s": [0.30, 0.25],
        }

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            reference_path = root / "reference.json"
            native_path = root / "native.json"
            provenance_path = root / "provenance.json"
            report_path = root / "report.json"
            reference_path.write_text(json.dumps(reference), encoding="utf-8")
            native_path.write_text(json.dumps(native), encoding="utf-8")
            provenance_path.write_text(json.dumps(provenance), encoding="utf-8")

            arguments = [
                "compare_native_measurements.py",
                "--reference", str(reference_path),
                "--native-audit", str(native_path),
                "--reference-provenance", str(provenance_path),
                "--report", str(report_path),
                "--full-corpus",
                "--expected-profiles", "2",
            ]
            with patch.object(sys, "argv", arguments):
                with contextlib.redirect_stdout(io.StringIO()):
                    exit_code = comparison.main()
            report = json.loads(report_path.read_text(encoding="utf-8"))

            self.assertEqual(exit_code, 0)
            self.assertEqual(report["comparison_scope"], "full_reference_corpus")
            self.assertTrue(report["coverage"]["full_reference_corpus_compared"])
            self.assertEqual(report["coverage"]["compared_profiles"], 2)
            self.assertEqual(report["coverage"]["matched_source_hashes"], 2)
            self.assertEqual(report["coverage"]["missing_reference_profiles"], [])
            self.assertEqual(report["coverage"]["missing_native_profiles"], [])
            self.assertTrue(
                report["body_mode_bank"]["body_mode_selection_population_matches"]
            )
            self.assertTrue(report["body_mode_bank"]["per_profile_body_arrays_compared"])
            self.assertTrue(
                report["body_mode_bank"]["decay_tau_comparable_to_full_reference_corpus"]
            )
            self.assertAlmostEqual(
                report["body_mode_bank"]["decay_tau_error_seconds"]["maximum_absolute_error"],
                0.05,
            )
            self.assertEqual(
                report["acceptance"]["structural_and_source_integrity"], "pass"
            )
            self.assertEqual(
                report["acceptance"]["acoustic_parity"],
                "not_evaluated_without_approved_tolerances",
            )

            # A full-corpus invocation must fail closed when even one native
            # profile is missing, rather than silently treating the remainder
            # as a valid subset.
            native["measurement_quality"]["profiles"].pop()
            native["source_sha256"].pop("full-61-layer-2.wav")
            native_path.write_text(json.dumps(native), encoding="utf-8")
            with patch.object(sys, "argv", arguments):
                with contextlib.redirect_stdout(io.StringIO()):
                    exit_code = comparison.main()
            incomplete_report = json.loads(report_path.read_text(encoding="utf-8"))

        self.assertEqual(exit_code, 2)
        self.assertEqual(
            incomplete_report["coverage"]["missing_native_profiles"], [[61, 48]]
        )
        self.assertEqual(
            incomplete_report["acceptance"]["structural_and_source_integrity"], "fail"
        )


if __name__ == "__main__":
    unittest.main()

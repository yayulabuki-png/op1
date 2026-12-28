#!/usr/bin/env python3
"""Compare native measurement audit data with the pinned Python reference corpus.

The default report is diagnostic only. It intentionally does not claim acoustic
parity or fail on numeric differences until reviewers provide an approved
field-level tolerance file with --tolerances.
"""
from __future__ import annotations

import argparse
import json
import math
import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path
from typing import Any


SCALAR_FIELDS = (
    "sample_rms",
    "sustain_gain",
    "onset_seconds",
    "duration_seconds",
    "peak_dbfs",
    "pitch_cents",
    "partial_detection_ratio",
    "partial_detected_count",
    "partial_searchable_count",
    "inharmonicity",
    "attack_seconds",
    "decay_t20_seconds",
    "stereo_correlation",
    "stereo_width_db",
)

PARTIAL_FIELDS = (
    "stable_ratio",
    "frequency_correction",
    "stable_stereo",
    "phase",
    "secondary_phase",
    "beat",
    "unison_level",
    "decay_t20",
)

TRACK_FIELDS = {
    "amplitude": "amplitude",
    "ratio": "ratio",
    "stereo": "stereo",
}

ARRAY_FIELDS = (
    "envelope_rms_relative_to_sample_rms",
    "noise_band_rms_relative_to_sample_rms",
    "noise_band_stereo_balance",
)

BODY_MODE_ARRAY_FIELDS = (
    "body_mode_excitation",
    "body_mode_stereo_balance",
)


def load_json(path: Path) -> dict[str, Any]:
    with path.open("r", encoding="utf-8") as stream:
        value = json.load(stream)
    if not isinstance(value, dict):
        raise ValueError(f"{path} must contain a JSON object")
    return value


def finite_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(float(value))


def circular_error(left: float, right: float) -> float:
    return abs(math.atan2(math.sin(left - right), math.cos(left - right)))


def native_velocity_from_reference_layer(layer: Any) -> int:
    """Map Meta Piano's 1-4 velocity layer to the native midpoint velocity.

    Profiles.cpp::measurementVelocityFromLayer uses layer * 32 - 16:
    layers 1, 2, 3, 4 therefore become MIDI velocities 16, 48, 80, 112.
    """
    if isinstance(layer, bool) or not isinstance(layer, int) or not 1 <= layer <= 4:
        raise ValueError(f"unsupported Meta Piano velocity layer: {layer!r}")
    return layer * 32 - 16


def percentile(values: list[float], percent: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    position = (len(ordered) - 1) * percent / 100.0
    low = math.floor(position)
    high = math.ceil(position)
    if low == high:
        return ordered[low]
    return ordered[low] * (high - position) + ordered[high] * (position - low)


def tolerance_field_key(field: str) -> str:
    """Collapse profile/array indices to a stable field-level tolerance key."""
    without_profile = re.sub(r"^MIDI \d+/velocity \d+\.", "", field)
    return re.sub(r"\[\d+\]", "[]", without_profile)


class Comparison:
    def __init__(self, tolerances: dict[str, Any] | None) -> None:
        self.errors: dict[str, list[float]] = defaultdict(list)
        self.tolerances_supplied = tolerances is not None
        self.tolerances = dict(tolerances or {})
        self.structure_errors: list[str] = []
        self.hash_mismatches: list[dict[str, str]] = []
        self.exact_mismatches: list[str] = []
        self.compared_profiles = 0
        self.matched_hashes = 0

    def structure(self, message: str) -> None:
        if len(self.structure_errors) < 100:
            self.structure_errors.append(message)

    def exact(self, message: str) -> None:
        if len(self.exact_mismatches) < 100:
            self.exact_mismatches.append(message)

    def numeric(self, field: str, reference: Any, native: Any) -> None:
        if not finite_number(reference) or not finite_number(native):
            self.structure(f"{field}: expected finite numeric values, got {reference!r} and {native!r}")
            return
        delta = float(native) - float(reference)
        error = circular_error(float(native), float(reference)) if field.endswith((".phase", ".secondary_phase")) else abs(delta)
        self.errors[field].append(error)


def compare_array(
    comparison: Comparison,
    field: str,
    reference: Any,
    native: Any,
    prefix: str = "",
) -> None:
    label = f"{prefix}.{field}" if prefix else field
    if not isinstance(reference, list) or not isinstance(native, list):
        comparison.structure(f"{label}: expected arrays")
        return
    if len(reference) != len(native):
        comparison.structure(f"{label}: array length {len(reference)} != {len(native)}")
        return

    for i, (ref_value, native_value) in enumerate(zip(reference, native)):
        if isinstance(ref_value, list) or isinstance(native_value, list):
            compare_array(comparison, f"{field}[{i}]", ref_value, native_value, prefix)
        else:
            comparison.numeric(f"{label}[{i}]", ref_value, native_value)


def compare_profile(comparison: Comparison, reference: dict[str, Any], native: dict[str, Any]) -> None:
    midi = reference.get("midi")
    velocity = reference.get("velocity_layer")
    label = f"MIDI {midi}/velocity {velocity}"

    for field in SCALAR_FIELDS:
        comparison.numeric(field, reference.get(field), native.get(field))

    # File identity is checked through the SHA-256 audit map, while audio format
    # metadata is expected to be preserved by the reader.
    for reference_key, native_key in (("sample_rate", "sample_rate_hz"), ("channels", "channels")):
        if reference.get(reference_key) != native.get(native_key):
            comparison.exact(
                f"{label}: {reference_key} {reference.get(reference_key)!r} != "
                f"{native_key} {native.get(native_key)!r}"
            )

    for field in ARRAY_FIELDS:
        compare_array(comparison, field, reference.get(field), native.get(field), label)

    reference_partials = reference.get("partials")
    native_partials = native.get("partials")
    if not isinstance(reference_partials, list) or not isinstance(native_partials, list):
        comparison.structure(f"{label}: partials must be arrays")
        return
    if len(reference_partials) != len(native_partials):
        comparison.structure(
            f"{label}: partial count {len(reference_partials)} != {len(native_partials)}"
        )
        return

    for index, (ref_partial, native_partial) in enumerate(zip(reference_partials, native_partials)):
        partial_label = f"{label}.partials[{index}]"
        if ref_partial is None:
            if native_partial.get("detected") is True:
                comparison.exact(f"{partial_label}: native detected a partial absent from the reference")
            continue
        if not isinstance(ref_partial, dict) or not isinstance(native_partial, dict):
            comparison.structure(f"{partial_label}: invalid partial record")
            continue
        if native_partial.get("detected") is not True:
            comparison.exact(f"{partial_label}: reference partial exists but native partial is not detected")
        for field in PARTIAL_FIELDS:
            comparison.numeric(f"partials.{field}", ref_partial.get(field), native_partial.get(field))
        for ref_key, native_key in TRACK_FIELDS.items():
            compare_array(comparison, native_key, ref_partial.get(ref_key), native_partial.get(native_key), f"partials[{index}]")
        fit_points = reference.get("partial_decay_fit_points", [])
        fitted = reference.get("partial_decay_t20_fitted", [])
        if index < len(fit_points) and fit_points[index] != native_partial.get("decay_fit_points"):
            comparison.exact(f"{partial_label}: decay_fit_points differs")
        if index < len(fitted) and fitted[index] != native_partial.get("decay_t20_fitted"):
            comparison.exact(f"{partial_label}: decay_t20_fitted differs")


def summarize(comparison: Comparison) -> dict[str, Any]:
    metrics: dict[str, Any] = {}
    numeric_pass = True
    expected_tolerance_fields = {
        tolerance_field_key(field) for field in comparison.errors
    }
    missing_tolerances = sorted(
        expected_tolerance_fields - set(comparison.tolerances)
    ) if comparison.tolerances_supplied else []
    unknown_tolerances = sorted(
        set(comparison.tolerances) - expected_tolerance_fields
    ) if comparison.tolerances_supplied else []

    for field, values in sorted(comparison.errors.items()):
        tolerance_key = tolerance_field_key(field)
        tolerance = comparison.tolerances.get(tolerance_key)
        metric: dict[str, Any] = {
            "value_count": len(values),
            "median_absolute_error": statistics.median(values) if values else None,
            "p95_absolute_error": percentile(values, 95.0),
            "maximum_absolute_error": max(values) if values else None,
            "tolerance_field": tolerance_key,
            "max_abs_tolerance": tolerance,
        }
        if tolerance is not None:
            within = max(values, default=0.0) <= float(tolerance)
            metric["within_tolerance"] = within
            numeric_pass = numeric_pass and within
        metrics[field] = metric

    tolerance_coverage_complete = (
        comparison.tolerances_supplied
        and not missing_tolerances
        and not unknown_tolerances
    )
    return {
        "metrics": metrics,
        "tolerances_evaluated": tolerance_coverage_complete,
        "numeric_tolerances_pass": (
            bool(tolerance_coverage_complete and numeric_pass)
            if comparison.tolerances_supplied else None
        ),
        "missing_tolerance_fields": missing_tolerances,
        "unknown_tolerance_fields": unknown_tolerances,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, required=True, help="MetaPianoMeasurements.json")
    parser.add_argument("--native-audit", type=Path, required=True, help="native detailed audit sidecar")
    parser.add_argument("--report", type=Path, required=True, help="output comparison report JSON")
    parser.add_argument("--tolerances", type=Path, help="reviewed JSON mapping metric paths to max absolute error")
    parser.add_argument("--reference-provenance", type=Path,
                        help="full-corpus MetaPianoData.provenance.json for the shared body-mode bank")
    parser.add_argument("--selected-midi", type=lambda value: [int(v) for v in value.split(",")],
                        help="comma-separated exact MIDI keys expected in a representative subset")
    parser.add_argument("--selected-layers", type=lambda value: [int(v) for v in value.split(",")],
                        help="comma-separated Meta Piano reference velocity layers expected in the subset")
    parser.add_argument("--body-mode-contributor-midi", type=lambda value: [int(v) for v in value.split(",")],
                        help="MIDI keys included to reproduce the shared body-mode selection cohort")
    parser.add_argument("--body-mode-contributor-layers", type=lambda value: [int(v) for v in value.split(",")],
                        help="Meta Piano layers included to reproduce shared body-mode selection")
    parser.add_argument("--expected-profiles", type=int, default=18)
    parser.add_argument("--full-corpus", action="store_true",
                        help="require every profile and source hash in the reference corpus")
    args = parser.parse_args()
    if (args.selected_midi is None) != (args.selected_layers is None):
        raise ValueError("--selected-midi and --selected-layers must be supplied together")
    if args.selected_layers is not None and any(layer < 1 or layer > 4 for layer in args.selected_layers):
        raise ValueError("selected Meta Piano velocity layers must be in the range 1-4")
    if (args.body_mode_contributor_midi is None) != (args.body_mode_contributor_layers is None):
        raise ValueError("--body-mode-contributor-midi and --body-mode-contributor-layers must be supplied together")
    if args.body_mode_contributor_midi is not None and args.selected_midi is None:
        raise ValueError("body-mode contributors require an explicit selected comparison subset")
    if args.body_mode_contributor_layers is not None and any(
        layer < 1 or layer > 4 for layer in args.body_mode_contributor_layers
    ):
        raise ValueError("body-mode contributor layers must be in the range 1-4")
    if args.full_corpus and args.selected_midi is not None:
        raise ValueError("--full-corpus cannot be combined with selected MIDI/layer subsets")
    if args.full_corpus and args.body_mode_contributor_midi is not None:
        raise ValueError("--full-corpus already includes the complete body-mode contributor population")

    reference = load_json(args.reference)
    native = load_json(args.native_audit)
    if not isinstance(reference.get("samples"), list):
        raise ValueError("reference corpus has no samples array")
    if native.get("detailed_analysis_schema_version") != 1:
        raise ValueError("native audit does not contain detailed-analysis schema version 1")

    native_quality = native.get("measurement_quality")
    native_profiles = native_quality.get("profiles") if isinstance(native_quality, dict) else None
    if not isinstance(native_profiles, list):
        raise ValueError("native audit has no measurement_quality.profiles array")

    tolerance_data = load_json(args.tolerances) if args.tolerances else None
    tolerances = tolerance_data.get("max_abs_error", {}) if tolerance_data else None
    if tolerances is not None:
        if not isinstance(tolerances, dict):
            raise ValueError("tolerance file must contain an object named max_abs_error")
        for field, value in tolerances.items():
            if not isinstance(field, str) or not field or not finite_number(value) or float(value) < 0.0:
                raise ValueError(
                    f"tolerance for {field!r} must be a finite, non-negative number"
                )

    comparison = Comparison(tolerances)
    native_by_key: dict[tuple[int, int], dict[str, Any]] = {}
    for profile in native_profiles:
        key = (int(profile["midi"]), int(profile["velocity"]))
        if key in native_by_key:
            comparison.structure(f"duplicate native profile key {key}")
        native_by_key[key] = profile

    all_reference_by_key: dict[tuple[int, int], dict[str, Any]] = {}
    for sample in reference["samples"]:
        midi = int(sample["midi"])
        layer = int(sample["velocity_layer"])
        native_velocity = native_velocity_from_reference_layer(layer)
        key = (midi, native_velocity)
        if key in all_reference_by_key:
            raise ValueError(f"duplicate reference MIDI/native-velocity identity: {key}")
        all_reference_by_key[key] = sample

    if args.full_corpus:
        expected_keys = set(all_reference_by_key)
        if len(expected_keys) != args.expected_profiles:
            raise ValueError(
                f"full reference corpus contains {len(expected_keys)} identities, "
                f"not --expected-profiles {args.expected_profiles}"
            )
    elif args.selected_midi is not None:
        expected_keys = {
            (midi, native_velocity_from_reference_layer(layer))
            for midi in args.selected_midi
            for layer in args.selected_layers
        }
        if len(expected_keys) != args.expected_profiles:
            raise ValueError(
                f"selected MIDI/layer set defines {len(expected_keys)} identities, "
                f"not --expected-profiles {args.expected_profiles}"
            )
    else:
        expected_keys = None

    body_mode_contributor_keys = set()
    if args.body_mode_contributor_midi is not None:
        body_mode_contributor_keys = {
            (midi, native_velocity_from_reference_layer(layer))
            for midi in args.body_mode_contributor_midi
            for layer in args.body_mode_contributor_layers
        }
    native_expected_keys = (
        expected_keys | body_mode_contributor_keys
        if expected_keys is not None else None
    )

    source_hashes = native.get("source_sha256", {})
    native_keys = set(native_by_key)
    if expected_keys is not None:
        reference_by_key = {
            key: all_reference_by_key[key]
            for key in expected_keys if key in all_reference_by_key
        }
        missing_reference = sorted(expected_keys - set(all_reference_by_key))
        missing_native = sorted(expected_keys - native_keys)
        unexpected_native = sorted(native_keys - native_expected_keys)
        missing_body_mode_reference = sorted(
            body_mode_contributor_keys - set(all_reference_by_key)
        )
        missing_body_mode_native = sorted(
            body_mode_contributor_keys - native_keys
        )
        integrity_keys = sorted(native_expected_keys)
    else:
        reference_by_key = all_reference_by_key
        missing_reference = [key for key in native_keys if key not in reference_by_key]
        missing_native = []
        unexpected_native = []
        missing_body_mode_reference = []
        missing_body_mode_native = []
        integrity_keys = sorted(set(reference_by_key).intersection(native_keys))
    joined = sorted(set(reference_by_key).intersection(native_keys))
    matched_body_mode_hashes = 0
    selected_hash_keys = expected_keys if expected_keys is not None else set(integrity_keys)
    for key in integrity_keys:
        ref_sample = all_reference_by_key.get(key)
        if ref_sample is None or key not in native_by_key:
            continue
        file_name = Path(str(ref_sample.get("file", ""))).name
        expected_hash = str(ref_sample.get("sha256", "")).lower()
        actual_hash = str(source_hashes.get(file_name, "")).lower()
        if not actual_hash:
            comparison.hash_mismatches.append({
                "file": file_name,
                "expected": expected_hash,
                "actual": "",
                "reason": "native audit did not hash this source file",
            })
        elif actual_hash != expected_hash:
            comparison.hash_mismatches.append({
                "file": file_name,
                "expected": expected_hash,
                "actual": actual_hash,
                "reason": "source SHA-256 mismatch",
            })
        else:
            if key in selected_hash_keys:
                comparison.matched_hashes += 1
            if key in body_mode_contributor_keys:
                matched_body_mode_hashes += 1

    full_reference_corpus_present = (
        len(native_profiles) == len(reference["samples"])
        and set(native_by_key) == set(all_reference_by_key)
        and not comparison.hash_mismatches
    )

    for key in joined:
        compare_profile(comparison, reference_by_key[key], native_by_key[key])
        comparison.compared_profiles += 1

    body_mode_bank = None
    if args.reference_provenance is not None:
        provenance = load_json(args.reference_provenance)
        if provenance.get("source_zip_sha256") != reference.get("source_zip_sha256"):
            raise ValueError("reference provenance and detailed samples refer to different source ZIP hashes")
        ref_frequencies = provenance.get("body_modes_hz")
        ref_decay = provenance.get("body_mode_tau_s")
        native_frequencies = native.get("body_mode_hz")
        native_decay = native.get("body_mode_tau_s")
        if not all(isinstance(v, list) for v in
                   (ref_frequencies, ref_decay, native_frequencies, native_decay)):
            raise ValueError("reference/native body-mode frequency and decay arrays are missing")
        if len(ref_frequencies) != len(native_frequencies) or len(ref_decay) != len(native_decay):
            raise ValueError("reference/native body-mode banks have different dimensions")
        frequency_errors = [
            abs(float(n) - float(r))
            for r, n in zip(ref_frequencies, native_frequencies)
        ]
        comparison.errors["body_mode_frequency_hz"].extend(frequency_errors)
        mode_axes_match = all(
            error <= 1e-3 for error in frequency_errors
        )
        contributor_cohort_present = (
            bool(body_mode_contributor_keys)
            and not missing_body_mode_reference
            and not missing_body_mode_native
            and matched_body_mode_hashes == len(body_mode_contributor_keys)
            and not comparison.hash_mismatches
        )
        body_mode_population_matches = (
            full_reference_corpus_present or contributor_cohort_present
        )
        decay_tau_comparable = full_reference_corpus_present
        body_arrays_comparable = mode_axes_match and body_mode_population_matches
        decay_errors = (
            [
                abs(float(n) - float(r))
                for r, n in zip(ref_decay, native_decay)
            ]
            if decay_tau_comparable else []
        )
        if decay_tau_comparable:
            comparison.errors["body_mode_decay_tau_seconds"].extend(decay_errors)

        body_mode_bank = {
            "reference_source_release": provenance.get("source_release"),
            "mode_count": len(ref_frequencies),
            "frequency_axis_matches_within_0_001_hz": mode_axes_match,
            "frequency_axis_error_hz": {
                "median_absolute_error": statistics.median(frequency_errors) if frequency_errors else None,
                "p95_absolute_error": percentile(frequency_errors, 95.0),
                "maximum_absolute_error": max(frequency_errors, default=None),
            },
            "decay_tau_comparable_to_full_reference_corpus": decay_tau_comparable,
            "decay_tau_error_seconds": ({
                "median_absolute_error": statistics.median(decay_errors) if decay_errors else None,
                "p95_absolute_error": percentile(decay_errors, 95.0),
                "maximum_absolute_error": max(decay_errors, default=None),
            } if decay_tau_comparable else None),
            "body_mode_contributor_profiles": len(body_mode_contributor_keys),
            "matched_body_mode_contributor_source_hashes": matched_body_mode_hashes,
            "body_mode_selection_population_matches": body_mode_population_matches,
            "per_profile_body_arrays_compared": body_arrays_comparable,
            "note": (
                "The native modal frequency bank is selected from the supplied contributor profiles. "
                "Use the same MIDI 48-84 / Meta Piano layer 2-4 cohort as the Python reference to "
                "compare mode axes and per-profile excitation/stereo arrays. Decay tau is compared "
                "only when the native audit covers the complete reference corpus."
            ),
        }
        if body_arrays_comparable:
            for key in joined:
                ref_profile = reference_by_key[key]
                native_profile = native_by_key[key]
                for field in BODY_MODE_ARRAY_FIELDS:
                    compare_array(
                        comparison, field, ref_profile.get(field),
                        native_profile.get(field), f"MIDI {key[0]}/velocity {key[1]}"
                    )

    summary = summarize(comparison)
    structural_ok = (
        comparison.compared_profiles == args.expected_profiles
        and len(native_profiles) == (
            len(native_expected_keys) if native_expected_keys is not None
            else args.expected_profiles
        )
        and not missing_reference
        and not missing_native
        and not missing_body_mode_reference
        and not missing_body_mode_native
        and not unexpected_native
        and not comparison.structure_errors
        and not comparison.hash_mismatches
    )
    report = {
        "schema_version": 1,
        "comparison_type": "native_cpp_vs_python_reference",
        "classification": "tolerance_evaluated" if comparison.tolerances_supplied else "diagnostic_only",
        "tolerance_policy": {
            "file": str(args.tolerances) if args.tolerances else None,
            "policy_id": tolerance_data.get("policy_id") if tolerance_data else None,
            "scope": tolerance_data.get("scope") if tolerance_data else None,
            "approval": tolerance_data.get("approval") if tolerance_data else None,
        },
        "comparison_scope": (
            "full_reference_corpus" if args.full_corpus
            else ("selected_subset" if expected_keys is not None else "unspecified")
        ),
        "reference": {
            "source_release": reference.get("source_release"),
            "source_archive": reference.get("source_archive"),
            "source_zip_sha256": reference.get("source_zip_sha256"),
            "sample_count": len(reference["samples"]),
        },
        "native": {
            "format_version": native.get("format_version"),
            "detailed_analysis_schema_version": native.get("detailed_analysis_schema_version"),
            "profile_count": len(native_profiles),
        },
        "coverage": {
            "expected_profiles": args.expected_profiles,
            "full_reference_corpus_compared": full_reference_corpus_present,
            "compared_profiles": comparison.compared_profiles,
            "native_profiles_received": len(native_profiles),
            "expected_native_profiles": (
                len(native_expected_keys) if native_expected_keys is not None
                else args.expected_profiles
            ),
            "body_mode_contributor_profiles": len(body_mode_contributor_keys),
            "matched_body_mode_contributor_source_hashes": matched_body_mode_hashes,
            "matched_source_hashes": comparison.matched_hashes,
            "reference_layer_to_native_velocity": {
                str(layer): native_velocity_from_reference_layer(layer)
                for layer in range(1, 5)
            },
            "selected_reference_profiles": len(reference_by_key),
            "missing_reference_profiles": [list(key) for key in missing_reference],
            "missing_native_profiles": [list(key) for key in missing_native],
            "missing_body_mode_reference_profiles": [list(key) for key in missing_body_mode_reference],
            "missing_body_mode_native_profiles": [list(key) for key in missing_body_mode_native],
            "unexpected_native_profiles": [list(key) for key in unexpected_native],
        },
        "body_mode_bank": body_mode_bank,
        "source_hash_mismatches": comparison.hash_mismatches,
        "structure_errors": comparison.structure_errors,
        "exact_mismatches": comparison.exact_mismatches,
        **summary,
        "acceptance": {
            "structural_and_source_integrity": "pass" if structural_ok else "fail",
            "acoustic_parity": (
                "not_evaluated_without_approved_tolerances"
                if not comparison.tolerances_supplied
                else (
                    "pass"
                    if structural_ok
                    and summary["tolerances_evaluated"]
                    and summary["numeric_tolerances_pass"] is True
                    and not comparison.exact_mismatches
                    else "fail"
                )
            ),
            "notice": (
                "No acoustic acceptance tolerances were supplied. This report measures differences only "
                "and must not be described as proof of acoustic parity."
                if not comparison.tolerances_supplied
                else (
                    "The approved field-level tolerance policy was applied to every numeric comparison. "
                    "The approval scope is limited to Meta Piano v1.0.1 note-profile measurements; "
                    "event, microphone-transfer, other-library, and perceptual listening parity are not covered."
                )
            ),
        },
    }
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    print(json.dumps({
        "classification": report["classification"],
        "compared_profiles": comparison.compared_profiles,
        "native_profiles_received": len(native_profiles),
        "matched_body_mode_contributor_source_hashes": matched_body_mode_hashes,
        "matched_source_hashes": comparison.matched_hashes,
        "structural_integrity": report["acceptance"]["structural_and_source_integrity"],
        "acoustic_parity": report["acceptance"]["acoustic_parity"],
        "metrics_reported": len(comparison.errors),
        "structure_errors": len(comparison.structure_errors),
        "exact_mismatches": len(comparison.exact_mismatches),
    }, indent=2))
    acceptance_ok = (
        not comparison.tolerances_supplied
        or report["acceptance"]["acoustic_parity"] == "pass"
    )
    return 0 if structural_ok and acceptance_ok else 2


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, KeyError, TypeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(2)

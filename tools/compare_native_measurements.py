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


class Comparison:
    def __init__(self, tolerances: dict[str, Any] | None) -> None:
        self.errors: dict[str, list[float]] = defaultdict(list)
        self.tolerances = tolerances or {}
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
    evaluated_any = False
    for field, values in sorted(comparison.errors.items()):
        tolerance = comparison.tolerances.get(field)
        metric: dict[str, Any] = {
            "value_count": len(values),
            "median_absolute_error": statistics.median(values) if values else None,
            "p95_absolute_error": percentile(values, 95.0),
            "maximum_absolute_error": max(values) if values else None,
            "max_abs_tolerance": tolerance,
        }
        if tolerance is not None:
            evaluated_any = True
            within = max(values, default=0.0) <= float(tolerance)
            metric["within_tolerance"] = within
            numeric_pass = numeric_pass and within
        metrics[field] = metric
    return {
        "metrics": metrics,
        "tolerances_evaluated": evaluated_any,
        "numeric_tolerances_pass": numeric_pass if evaluated_any else None,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, required=True, help="MetaPianoMeasurements.json")
    parser.add_argument("--native-audit", type=Path, required=True, help="native detailed audit sidecar")
    parser.add_argument("--report", type=Path, required=True, help="output comparison report JSON")
    parser.add_argument("--tolerances", type=Path, help="reviewed JSON mapping metric paths to max absolute error")
    parser.add_argument("--expected-profiles", type=int, default=18)
    args = parser.parse_args()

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
    if tolerances is not None and not isinstance(tolerances, dict):
        raise ValueError("tolerance file must contain an object named max_abs_error")

    comparison = Comparison(tolerances)
    native_by_key: dict[tuple[int, int], dict[str, Any]] = {}
    for profile in native_profiles:
        key = (int(profile["midi"]), int(profile["velocity"]))
        if key in native_by_key:
            comparison.structure(f"duplicate native profile key {key}")
        native_by_key[key] = profile

    reference_by_key: dict[tuple[int, int], dict[str, Any]] = {}
    reference_layer_by_native_key: dict[tuple[int, int], int] = {}
    for sample in reference["samples"]:
        midi = int(sample["midi"])
        layer = int(sample["velocity_layer"])
        native_velocity = native_velocity_from_reference_layer(layer)
        key = (midi, native_velocity)
        if key in reference_by_key:
            raise ValueError(f"duplicate reference MIDI/native-velocity identity: {key}")
        reference_by_key[key] = sample
        reference_layer_by_native_key[key] = layer

    source_hashes = native.get("source_sha256", {})
    selected_keys = sorted(native_by_key)
    missing_reference = [key for key in selected_keys if key not in reference_by_key]
    missing_native = [key for key in reference_by_key if key not in native_by_key]
    joined = sorted(set(reference_by_key).intersection(native_by_key))

    for key in joined:
        ref_sample = reference_by_key[key]
        native_sample = native_by_key[key]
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
            comparison.matched_hashes += 1
        compare_profile(comparison, ref_sample, native_sample)
        comparison.compared_profiles += 1

    summary = summarize(comparison)
    structural_ok = (
        comparison.compared_profiles == args.expected_profiles
        and len(native_profiles) == args.expected_profiles
        and not missing_reference
        and not missing_native
        and not comparison.structure_errors
        and not comparison.hash_mismatches
    )
    report = {
        "schema_version": 1,
        "comparison_type": "native_cpp_vs_python_reference",
        "classification": "diagnostic_only" if not comparison.tolerances else "tolerance_evaluated",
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
            "compared_profiles": comparison.compared_profiles,
            "matched_source_hashes": comparison.matched_hashes,
            "reference_layer_to_native_velocity": {
                str(layer): native_velocity_from_reference_layer(layer)
                for layer in range(1, 5)
            },
            "missing_reference_profiles": [list(key) for key in missing_reference],
            "missing_native_profiles": [list(key) for key in missing_native],
        },
        "source_hash_mismatches": comparison.hash_mismatches,
        "structure_errors": comparison.structure_errors,
        "exact_mismatches": comparison.exact_mismatches,
        **summary,
        "acceptance": {
            "structural_and_source_integrity": "pass" if structural_ok else "fail",
            "acoustic_parity": (
                "not_evaluated_without_approved_tolerances"
                if not comparison.tolerances
                else ("pass" if summary["numeric_tolerances_pass"] and not comparison.exact_mismatches else "fail")
            ),
            "notice": (
                "No acoustic acceptance tolerances were supplied. This report measures differences only "
                "and must not be described as proof of acoustic parity."
            ),
        },
    }
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    print(json.dumps({
        "classification": report["classification"],
        "compared_profiles": comparison.compared_profiles,
        "matched_source_hashes": comparison.matched_hashes,
        "structural_integrity": report["acceptance"]["structural_and_source_integrity"],
        "acoustic_parity": report["acceptance"]["acoustic_parity"],
        "metrics_reported": len(comparison.errors),
        "structure_errors": len(comparison.structure_errors),
        "exact_mismatches": len(comparison.exact_mismatches),
    }, indent=2))
    return 0 if structural_ok else 2


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, KeyError, TypeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(2)

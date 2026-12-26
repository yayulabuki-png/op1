"""Static contract tests between the Kontakt KSP exporter and Python importer.

These tests verify the text-record schema emitted by the KSP source. They do
not compile or execute KSP; that still requires a real Kontakt installation.
"""
from __future__ import annotations

import unittest
from pathlib import Path

from measurement_engine.kontakt import MAP_MAGIC, ZONE_FIELDS


ROOT = Path(__file__).resolve().parents[1]
KSP_PATH = ROOT / "kontakt" / "PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp"
KSP_AVAILABLE = KSP_PATH.is_file()
KSP_SOURCE = KSP_PATH.read_text(encoding="utf-8") if KSP_AVAILABLE else ""


def concat_parts(record_type: str) -> list[str]:
    """Return the ordered KSP concatenation tokens for one emitted row."""
    marker = f'!zone_rows[$row] := "{record_type}|'
    matches = [
        line.strip()
        for line in KSP_SOURCE.splitlines()
        if marker in line
    ]
    if len(matches) != 1:
        raise AssertionError(
            f"Expected exactly one {record_type} row expression, got {len(matches)}"
        )
    expression = matches[0].split(":=", 1)[1]
    return [part.strip() for part in expression.split("&")]


def expected_concat_parts(record_type: str, fields: list[str]) -> list[str]:
    """Build the exact token sequence for a tag followed by pipe-delimited fields."""
    result = [f'"{record_type}|"']
    for index, field in enumerate(fields):
        if index:
            result.append('"|"')
        result.append(field)
    return result


@unittest.skipUnless(
    KSP_AVAILABLE,
    "optional Kontakt zone-map integration is not included in this source tree",
)
class KontaktKspExporterContractTests(unittest.TestCase):
    def test_map_magic_and_zone_field_count_match_importer(self):
        self.assertEqual(MAP_MAGIC, ("PURE_PIANO_KONTAKT_MAP", "1"))
        self.assertIn(
            '!zone_rows[$row] := "PURE_PIANO_KONTAKT_MAP|1"',
            KSP_SOURCE,
        )
        self.assertEqual(ZONE_FIELDS, 22)

    def test_zone_record_fields_match_python_importer_order(self):
        fields = [
            "num_to_str($zone_index)",
            "num_to_str($zone_id)",
            "get_sample($zone_id, $NI_FILE_FULL_PATH_OS)",
            "get_sample($zone_id, $NI_FILE_EXTENSION)",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_LOW_KEY))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_HIGH_KEY))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_ROOT_KEY))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_LOW_VELO))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_HIGH_VELO))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_FADE_LOW_KEY))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_FADE_HIGH_KEY))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_FADE_LOW_VELO))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_FADE_HIGH_VELO))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_TUNE))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_VOLUME))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_PAN))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_GROUP))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_SAMPLE_START))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_SAMPLE_END))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_SAMPLE_MOD_RANGE))",
            "num_to_str(get_zone_par($zone_id, $ZONE_PAR_SAMPLE_RATE))",
        ]
        self.assertEqual(
            concat_parts("ZONE"),
            expected_concat_parts("ZONE", fields),
        )
        self.assertEqual(1 + len(fields), ZONE_FIELDS)

    def test_group_record_contains_group_index_and_cycle_class(self):
        fields = [
            "num_to_str($group_index)",
            "num_to_str($cycle_class)",
        ]
        self.assertEqual(
            concat_parts("GROUP"),
            expected_concat_parts("GROUP", fields),
        )
        self.assertIn(
            "= $START_CRITERIA_CYCLE_ROUND_ROBIN",
            KSP_SOURCE,
        )
        # Random cycle is intentionally not exported as round-robin metadata.
        self.assertNotIn(
            "= $START_CRITERIA_CYCLE_RANDOM",
            KSP_SOURCE,
        )

    def test_loop_record_field_order_matches_importer(self):
        fields = [
            "num_to_str($zone_id)",
            "num_to_str($loop_index)",
            "num_to_str(get_loop_par($zone_id, $loop_index, $LOOP_PAR_MODE))",
            "num_to_str(get_loop_par($zone_id, $loop_index, $LOOP_PAR_START))",
            "num_to_str(get_loop_par($zone_id, $loop_index, $LOOP_PAR_LENGTH))",
            "num_to_str(get_loop_par($zone_id, $loop_index, $LOOP_PAR_XFADE))",
            "num_to_str(get_loop_par($zone_id, $loop_index, $LOOP_PAR_COUNT))",
            "num_to_str(get_loop_par($zone_id, $loop_index, $LOOP_PAR_TUNING))",
        ]
        self.assertEqual(
            concat_parts("LOOP"),
            expected_concat_parts("LOOP", fields),
        )
        self.assertIn("while ($loop_index < 8", KSP_SOURCE)

    def test_export_uses_async_save_and_reports_completion(self):
        self.assertIn("$save_id := save_array(!zone_rows, 0)", KSP_SOURCE)
        self.assertIn("if ($NI_ASYNC_ID = $save_id)", KSP_SOURCE)
        self.assertIn("if ($NI_ASYNC_EXIT_STATUS = 1)", KSP_SOURCE)
        self.assertIn(
            "Kontakt zone map saved.",
            KSP_SOURCE,
        )
        self.assertIn(
            "Kontakt zone-map export canceled or failed.",
            KSP_SOURCE,
        )


if __name__ == "__main__":
    unittest.main()

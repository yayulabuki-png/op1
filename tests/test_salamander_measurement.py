"""Tests for the Salamander Grand Piano v3 SFZ layout reader."""
from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from measurement_engine.salamander import _sfz_event_samples, parse_sfz_layout


class SalamanderLayoutTests(unittest.TestCase):
    def test_reads_all_sixteen_velocity_layers_and_full_key_ranges(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = root / "Data"
            (root / "Samples").mkdir()
            data.mkdir()
            (root / "Piano.sfz").write_text(
                "<control>\ndefault_path=Samples/\n#define $EXT flac\n",
                encoding="utf-8",
            )
            groups = []
            ranges = (
                (1, 26), (27, 34), (35, 36), (37, 43),
                (44, 46), (47, 50), (51, 56), (57, 64),
                (65, 72), (73, 80), (81, 88), (89, 96),
                (97, 104), (105, 112), (113, 120), (121, 127),
            )
            for layer, (low, high) in enumerate(ranges, start=1):
                groups.append(
                    f'<group> #include "Data/vel_{layer:02d}.txt" '
                    f'lovel={low} hivel={high} #include "Data/region.txt"'
                )
                (data / f"vel_{layer:02d}.txt").write_text(
                    f"#define $VEL v{layer}\n", encoding="utf-8"
                )
            (data / "notes.txt").write_text("\n".join(groups), encoding="utf-8")
            (data / "region.txt").write_text(
                "<region> lokey=21 hikey=108 pitch_keycenter=60 "
                "sample=C4$VEL.$EXT\n",
                encoding="utf-8",
            )
            layout = parse_sfz_layout(root)
            self.assertEqual(len(layout["velocity_layers"]), 16)
            self.assertEqual(layout["velocity_layers"][0]["tag"], "v1")
            self.assertEqual(layout["velocity_layers"][-1]["tag"], "v16")
            self.assertEqual(len(layout["key_regions"]), 88)
            self.assertEqual(layout["key_regions"][21]["center"], 60)
            self.assertEqual(layout["key_regions"][108]["center"], 60)


    def test_reads_salamander_pedal_groups_with_separate_group_labels(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = root / "Data"
            samples = root / "Samples"
            data.mkdir()
            samples.mkdir()
            (data / "hammer.txt").write_text(
                "<region> key=60 sample=rel1.$EXT\\n", encoding="utf-8"
            )
            (data / "str_res.txt").write_text(
                "<group> group_label=harmL lovel=45\\n"
                "<region> lokey=60 hikey=60 pitch_keycenter=60 sample=harmLC4.$EXT\\n",
                encoding="utf-8",
            )
            (data / "pedal.txt").write_text(
                "<group>\\ngroup_label=pedalD\\n"
                "<region> sample=pedalD1.$EXT\\n"
                "<group>\\ngroup_label=pedalU\\n"
                "<region> sample=pedalU1.$EXT\\n",
                encoding="utf-8",
            )
            for name in ("rel1.flac", "harmLC4.flac", "pedalD1.flac", "pedalU1.flac"):
                (samples / name).write_bytes(b"test")
            events = _sfz_event_samples(root, samples, "flac")
            event_types = [event["event_type"] for event in events]
            self.assertEqual(event_types.count("release"), 1)
            self.assertEqual(event_types.count("string_contact"), 1)
            self.assertEqual(event_types.count("pedal_sustain_down"), 1)
            self.assertEqual(event_types.count("pedal_sustain_up"), 1)


if __name__ == "__main__":
    unittest.main()

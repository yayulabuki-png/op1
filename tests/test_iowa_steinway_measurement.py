"""Tests for the University of Iowa Steinway B source mapping."""
from __future__ import annotations

import unittest

from tools.measure_iowa_steinway_b import (
    DYNAMIC_VELOCITY,
    SampleLinkParser,
    midi_from_name,
)


class IowaSteinwayMappingTests(unittest.TestCase):
    def test_flat_pitch_names_map_to_midi_notes(self):
        self.assertEqual(midi_from_name("Piano.pp.Bb0.aiff"), ("pp", 22, 22))
        self.assertEqual(midi_from_name("Piano.mf.Db3.aiff"), ("mf", 49, 64))
        self.assertEqual(midi_from_name("Piano.ff.C8.aiff"), ("ff", 108, 106))

    def test_dynamic_labels_use_documented_representative_velocities(self):
        self.assertEqual(DYNAMIC_VELOCITY, {"pp": 22, "mf": 64, "ff": 106})

    def test_sample_links_with_spaces_are_percent_encoded(self):
        parser = SampleLinkParser()
        parser.feed(
            '<a href="sound files/MIS/Piano_Other/piano/Piano.pp.Bb0.aiff">'
            "Piano.pp.Bb0.aiff</a>"
        )
        self.assertEqual(len(parser.links), 1)
        url = next(iter(parser.links))
        self.assertIn("sound%20files", url)
        self.assertTrue(url.endswith("Piano.pp.Bb0.aiff"))


if __name__ == "__main__":
    unittest.main()

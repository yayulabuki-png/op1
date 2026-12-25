"""Unit tests for VCSL Kawai Grand SFZ zone expansion."""
from __future__ import annotations

import unittest

from tools.measure_vcsl_kawai import expand_profile_map, parse_sfz_regions


class VcslKawaiSfzTests(unittest.TestCase):
    def test_parses_sustain_regions_and_skips_release_regions(self):
        sfz = """
<group>
trigger=attack
<region>
sample=Grand Piano, Kawai/Sustains/GPiano_sus_C4_v1_rr1_Player.wav
pitch_keycenter=60
lokey=59
hikey=60
lovel=1
hivel=64
<region>
sample=Grand Piano, Kawai/Sustains/GPiano_sus_C4_v2_rr1_Player.wav
pitch_keycenter=60
lokey=59
hikey=60
lovel=65
hivel=127
<region>
sample=Grand Piano, Kawai/Releases/GPiano_rel_C4_v1_rr1_Player.wav
pitch_keycenter=60
lokey=59
hikey=60
lovel=1
hivel=127
"""
        regions = parse_sfz_regions(sfz)
        self.assertEqual(len(regions), 2)
        profiles = expand_profile_map(regions, low_key=59, high_key=60)
        self.assertEqual(len(profiles), 4)
        self.assertEqual(
            [(midi, velocity) for midi, velocity, _ in profiles],
            [(59, 32), (59, 96), (60, 32), (60, 96)],
        )

    def test_clamps_top_sfZ_zone_to_supported_88_key_range(self):
        sfz = """
<region>
sample=Grand Piano, Kawai/Sustains/GPiano_sus_C8_v1_rr1_Player.wav
pitch_keycenter=108
lokey=108
hikey=109
lovel=0
hivel=127
"""
        regions = parse_sfz_regions(sfz)
        self.assertEqual(regions[0].high_key, 108)
        self.assertEqual(len(expand_profile_map(regions, low_key=108, high_key=108)), 1)

    def test_rejects_velocity_gap(self):
        sfz = """
<region>
sample=Grand Piano, Kawai/Sustains/low.wav
pitch_keycenter=60
lokey=60
hikey=60
lovel=1
hivel=50
<region>
sample=Grand Piano, Kawai/Sustains/high.wav
pitch_keycenter=60
lokey=60
hikey=60
lovel=60
hivel=127
"""
        regions = parse_sfz_regions(sfz)
        with self.assertRaisesRegex(ValueError, "Velocity gap"):
            expand_profile_map(regions, low_key=60, high_key=60)


if __name__ == "__main__":
    unittest.main()

"""Unit tests for VCSL Kawai Grand SFZ zone expansion."""
from __future__ import annotations

import unittest

import json
import tempfile
from pathlib import Path
import numpy as np
import soundfile as sf

from tools.measure_vcsl_kawai import (
    expand_profile_map,
    measure_prepared_profiles,
    parse_sfz_regions,
)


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

    def test_vcsl_prepared_profiles_measure_without_mapping_csv(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            processed = root / "mapped"
            processed.mkdir()
            sample_rate = 48000
            time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
            envelope = np.exp(-time * 2.0)
            audio = envelope * (
                0.45 * np.sin(2.0 * np.pi * 440.0 * time)
                + 0.18 * np.sin(2.0 * np.pi * 880.0 * time + 0.2)
                + 0.08 * np.sin(2.0 * np.pi * 1320.0 * time + 0.4)
            )
            source = processed / "MIDI069_vel064.wav"
            sf.write(source, audio, sample_rate, format="WAV", subtype="FLOAT")
            output = root / "Measured Kawai.fmpreset"

            report = measure_prepared_profiles(
                processed, output, [(source, 69, 64)]
            )

            self.assertTrue(output.is_file())
            self.assertIsNone(report["mapping_csv"])
            self.assertEqual(report["source_audio_profiles"], 1)
            self.assertFalse((processed / "mapping.csv").exists())
            sidecar = json.loads(
                output.with_suffix(".fmpreset.json").read_text(encoding="utf-8")
            )
            self.assertIsNone(sidecar["mapping_csv"])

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

"""Regression tests for the offline measurement module and .fmpreset writer."""
from __future__ import annotations

import struct
import tempfile
import unittest
from pathlib import Path

import numpy as np

from measurement_engine.cli import canonical_filename, infer_mapping, normalize_layer
from measurement_engine.preset import MAGIC, write_preset


class MeasurementMappingTests(unittest.TestCase):
    def test_meta_style_filename_mapping(self):
        self.assertEqual(infer_mapping(Path("INSPiano_Vel03_C4_01.wav")), (60, 3))

    def test_note_velocity_filename_mapping(self):
        self.assertEqual(infer_mapping(Path("C3_vel80.wav")), (48, 3))
        self.assertEqual(infer_mapping(Path("MIDI60_layer4.wav")), (60, 4))

    def test_canonical_filename_and_velocity_normalization(self):
        self.assertEqual(canonical_filename(60, 1), "INSPiano_Vel01_C4_01.wav")
        self.assertEqual(normalize_layer(16), 1)
        self.assertEqual(normalize_layer(48), 2)
        self.assertEqual(normalize_layer(80), 3)
        self.assertEqual(normalize_layer(112), 4)
        with self.assertRaises(ValueError):
            normalize_layer(5)
        with self.assertRaises(ValueError):
            normalize_layer(128)


class PresetWriterTests(unittest.TestCase):
    def test_sparse_profile_writes_versioned_parameter_preset(self):
        item = {
            "midi": 60,
            "layer": 1,
            "file": "C4_vel16.wav",
            "pitch_cents": 1.25,
            "inharmonicity": 0.0002,
            "attack": 0.028,
            "decay_t20": 2.5,
            "sample_rms": 0.12,
            "sustain_gain": 1.0,
            "stereo_corr": 0.9,
            "stereo_width_db": -18.0,
            "envelope": [1.0] * 27,
            "noise": [[0.0] * 22 for _ in range(10)],
            "noise_stereo": [[0.0] * 22 for _ in range(10)],
            "body_freqs": np.linspace(0.0, 24000.0, 1024),
            "body_residual": np.zeros(1024),
            "body_residual_left": np.zeros(1024),
            "body_residual_right": np.zeros(1024),
            "partials": [None] * 128,
        }
        body_metadata = {
            "body_mode_hz": [50.0 + 80.0 * i for i in range(24)],
            "body_mode_tau_s": [0.3] * 24,
        }
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "measured.fmpreset"
            report = write_preset([item], output, "Test Tone", body_metadata)
            payload = output.read_bytes()
            self.assertEqual(payload[:8], MAGIC)
            header = struct.unpack_from("<9I", payload, 8)
            self.assertEqual(header, (1, 88, 4, 128, 27, 22, 10, 24, 1))
            offset = 8 + 9 * 4
            name_length, factory_body_modes = struct.unpack_from("<II", payload, offset)
            self.assertEqual(factory_body_modes, 1)
            self.assertEqual(payload[offset + 8:offset + 8 + name_length], b"Test Tone")
            self.assertGreater(report["preset_bytes"], 1000)
            self.assertFalse(report["contains_pcm_audio"])
            self.assertTrue(output.with_suffix(".fmpreset.json").is_file())


if __name__ == "__main__":
    unittest.main()

"""Regression tests for the offline measurement module and .fmpreset writer."""
from __future__ import annotations

import copy
import io
import struct
import tempfile
import unittest
import sys
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

import numpy as np
import soundfile as sf

from tools import generate_meta_piano_data as analysis

from measurement_engine.cli import (
    canonical_filename, discover_profiles, infer_mapping, normalize_layer, normalize_velocity, SUPPORTED,
    main as measurement_main,
)
from measurement_engine.preset import MAGIC, write_preset


class MeasurementAnalysisTests(unittest.TestCase):
    def test_mono_pcm_wav_is_accepted_for_user_imports(self):
        sample_rate = 48000
        time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
        envelope = np.exp(-time * 1.1)
        mono = (0.6 * np.sin(2.0 * np.pi * 440.0 * time) +
                0.18 * np.sin(2.0 * np.pi * 880.0 * time)) * envelope
        stream = io.BytesIO()
        sf.write(stream, mono.astype(np.float32), sample_rate,
                 format="WAV", subtype="PCM_16")
        payload = stream.getvalue()
        with self.assertRaises(ValueError):
            analysis.analyze_wav("INSPiano_Vel03_A4_01.wav", payload)
        measured = analysis.analyze_wav(
            "INSPiano_Vel03_A4_01.wav", payload, strict_format=False)
        self.assertEqual(measured["midi"], 69)
        self.assertEqual(measured["layer"], 3)
        self.assertGreater(measured["partial_detected_count"], 0)


    def test_lossless_flac_sample_path_is_supported(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sample_rate = 96000
            time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
            envelope = np.exp(-time * 1.0)
            audio = envelope * (
                0.55 * np.sin(2.0 * np.pi * 261.625565 * time)
                + 0.18 * np.sin(2.0 * np.pi * 523.25113 * time)
            )
            source = root / "C4_vel80.flac"
            sf.write(source, audio, sample_rate, format="FLAC", subtype="PCM_24")

            self.assertIn(".flac", SUPPORTED)
            profiles = discover_profiles(root, None)
            self.assertEqual(len(profiles), 1)
            self.assertEqual((profiles[0][1], profiles[0][2]), (60, 80))
            measured = analysis.analyze_wav(
                "INSPiano_Vel03_C4_01.wav", source, strict_format=False
            )
            self.assertEqual(measured["sample_rate"], sample_rate)
            self.assertGreater(measured["partial_detected_count"], 0)



    def test_lossy_companded_audio_is_rejected_for_precision_analysis(self):
        with tempfile.TemporaryDirectory() as directory:
            sample_rate = 48000
            time = np.arange(sample_rate, dtype=np.float64) / sample_rate
            audio = 0.25 * np.sin(2.0 * np.pi * 440.0 * time)
            source = Path(directory) / "C4_vel80-ulaw.wav"
            sf.write(source, audio, sample_rate, format="WAV", subtype="ULAW")
            with self.assertRaisesRegex(ValueError, "linear PCM or IEEE float"):
                analysis.analyze_wav(
                    "INSPiano_Vel03_C4_01.wav", source, strict_format=False
                )

class OptionalKontaktDependencyTests(unittest.TestCase):
    def test_standard_audio_folder_measurement_does_not_import_kontakt(self):
        sample_rate = 48000
        time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
        envelope = np.exp(-time * 1.1)
        left = envelope * (
            0.55 * np.sin(2.0 * np.pi * 261.625565 * time)
            + 0.16 * np.sin(2.0 * np.pi * 523.25113 * time)
        )
        right = envelope * (
            0.52 * np.sin(2.0 * np.pi * 261.625565 * time + 0.025)
            + 0.15 * np.sin(2.0 * np.pi * 523.25113 * time + 0.1)
        )

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            audio_dir = root / "audio"
            audio_dir.mkdir()
            sf.write(
                audio_dir / "C4_vel80.wav", np.column_stack((left, right)),
                sample_rate, format="WAV", subtype="PCM_24",
            )
            output = root / "Measured.fmpreset"

            # Make any accidental import of the Kontakt-only implementation fail.
            with patch.dict(sys.modules, {
                "measurement_engine.kontakt": None,
                "scipy": None,
                "scipy.signal": None,
            }):
                with redirect_stdout(io.StringIO()):
                    status = measurement_main([
                        "--input-dir", str(audio_dir),
                        "--output", str(output),
                        "--name", "WAV-only fixture",
                        "--workers", "1",
                    ])

            self.assertEqual(status, 0)
            self.assertTrue(output.is_file())
            self.assertTrue(output.with_suffix(".fmpreset.json").is_file())


class MeasurementMappingTests(unittest.TestCase):
    def test_meta_style_filename_mapping(self):
        self.assertEqual(infer_mapping(Path("INSPiano_Vel03_C4_01.wav")), (60, 80))
        self.assertEqual(infer_mapping(Path("INSPiano_Vel03_C4_01.aiff")), (60, 80))
        self.assertEqual(infer_mapping(Path("INSPiano_Vel03_C4_01.aif")), (60, 80))

    def test_note_velocity_filename_mapping(self):
        self.assertEqual(infer_mapping(Path("C3_vel80.wav")), (48, 80))
        self.assertEqual(infer_mapping(Path("MIDI60_layer4.wav")), (60, 112))
        self.assertEqual(infer_mapping(Path("MIDI60_vel3.wav")), (60, 3))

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
        self.assertEqual(normalize_velocity(127), 127)
        with self.assertRaises(ValueError):
            normalize_velocity(128)


class PresetWriterTests(unittest.TestCase):
    def test_sparse_profile_writes_versioned_parameter_preset(self):
        item = {
            "midi": 60,
            "layer": 1,
            "velocity": 16,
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
        def partial_fixture(ratio):
            return {
                "phase": 0.25, "secondary_phase": -0.15, "beat": 0.0,
                "unison_level": 0.0, "decay_t20": 1.4,
                "amplitude": [0.22] * 22, "ratio": [ratio] * 22,
                "stereo": [0.0] * 22, "stable_ratio": ratio,
                "frequency_correction": 1.0,
            }

        item["inharmonicity"] = 0.06
        item["partials"][12] = partial_fixture(64.006)
        # An intentionally out-of-range curve is clipped to the shared cap,
        # while its report metadata describes the stored 65.0x limit.
        item["partials"][13] = partial_fixture(0.40)
        item["partials"][14] = partial_fixture(70.0)
        item["partials"][14]["stable_ratio"] = 65.0
        body_metadata = {
            "body_mode_hz": [50.0 + 80.0 * i for i in range(24)],
            "body_mode_tau_s": [0.3] * 24,
            "source_release": "meta-piano-v1.0.1",
        }
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "measured.fmpreset"
            report = write_preset([item], output, "Test Tone", body_metadata)
            payload = output.read_bytes()
            self.assertEqual(payload[:8], MAGIC)
            header = struct.unpack_from("<9I", payload, 8)
            self.assertEqual(header, (3, 88, 1, 128, 27, 22, 10, 24, 1))
            offset = 8 + 9 * 4
            name_length, factory_body_modes = struct.unpack_from("<II", payload, offset)
            note_offset = offset + 8 + name_length + 4 + 2 * 24 * 4 + 8
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, note_offset + 4)[0], 0.06, places=6
            )
            first_partial_offset = (
                note_offset + 8 * 4 + 27 * 4 +
                2 * 10 * 22 * 4 + 2 * 24 * 4
            )
            partial_stride = 5 * 4 + 3 * 22 * 4 + 4
            ratio_offset = first_partial_offset + 5 * 4 + 22 * 4
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, ratio_offset + 12 * partial_stride)[0],
                64.006, places=5,
            )
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, ratio_offset + 13 * partial_stride)[0],
                0.40, places=6,
            )
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, ratio_offset + 14 * partial_stride)[0],
                65.0, places=5,
            )
            self.assertEqual(factory_body_modes, 1)
            self.assertEqual(
                struct.unpack_from("<II", payload, offset + 8 + name_length + 4 + 2 * 24 * 4)[0:2],
                (60, 16),
            )
            self.assertEqual(payload[offset + 8:offset + 8 + name_length], b"Test Tone")
            self.assertGreater(report["preset_bytes"], 1000)
            self.assertEqual(report["preset_file"], "measured.fmpreset")
            self.assertNotIn(str(directory), output.with_suffix(".fmpreset.json").read_text(encoding="utf-8"))
            self.assertFalse(report["contains_pcm_audio"])
            quality = report["measurement_quality"]
            self.assertEqual(quality["sample_rate_range_hz"], [0, 0])
            self.assertEqual(quality["profiles"][0]["analysis_channel"], "unknown")
            self.assertEqual(quality["clipped_profile_count"], 0)
            self.assertAlmostEqual(quality["profiles"][0]["partial_frequency_ratio_max"],
                                   65.0, places=5)
            self.assertAlmostEqual(quality["profiles"][0]["partial_frequency_ratio_min"],
                                   0.40, places=6)
            self.assertEqual(
                quality["profiles"][0]["partial_frequency_ratios_outside_0_90_1_10"], 3
            )
            self.assertTrue(output.with_suffix(".fmpreset.json").is_file())

            # The writer accepts ten independently sampled velocities on one
            # key and stores their actual MIDI values rather than fixed slots.
            velocities = (8, 20, 32, 44, 56, 68, 80, 92, 104, 116)
            profiles = []
            for velocity in velocities:
                profile = copy.deepcopy(item)
                profile["velocity"] = velocity
                profile["file"] = f"C4_vel{velocity}.wav"
                profiles.append(profile)
            expanded = Path(directory) / "ten-velocity.fmpreset"
            expanded_report = write_preset(
                profiles, expanded, "Ten Velocity Profiles", body_metadata
            )
            expanded_payload = expanded.read_bytes()
            expanded_header = struct.unpack_from("<9I", expanded_payload, 8)
            self.assertEqual(expanded_header, (3, 88, 10, 128, 27, 22, 10, 24, 10))
            self.assertEqual(expanded_report["min_velocity_profiles_per_key"], 10)
            self.assertEqual(expanded_report["velocity_values_covered"], list(velocities))
            self.assertFalse(expanded_report["contains_pcm_audio"])


if __name__ == "__main__":
    unittest.main()

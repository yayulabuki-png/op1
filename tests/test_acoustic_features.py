"""Regression tests for parameter-only transient and microphone measurement."""
from __future__ import annotations

import io
import unittest
from unittest import mock
import tempfile
from pathlib import Path

import numpy as np
import soundfile as sf

from measurement_engine.acoustic_features import (
    EVENT_BAND_COUNT,
    _close_audio,
    _read,
    _stereo_statistics,
    analyze_event,
    compare_microphone_captures,
)


def encode(audio: np.ndarray, sample_rate: int) -> bytes:
    stream = io.BytesIO()
    sf.write(stream, audio.astype(np.float32), sample_rate,
             format="WAV", subtype="PCM_24")
    return stream.getvalue()


class AcousticFeatureTests(unittest.TestCase):
    def test_event_audio_path_is_decoded_incrementally_to_a_memmap(self):
        sr = 48000
        time = np.arange(300_000, dtype=np.float64) / sr
        expected = np.column_stack((
            0.2 * np.sin(2.0 * np.pi * 220.0 * time),
            0.15 * np.sin(2.0 * np.pi * 330.0 * time),
        ))
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "long-event.wav"
            sf.write(path, expected, sr, format="WAV", subtype="DOUBLE")
            read_sizes = []
            original_read = sf.SoundFile.read

            def record_chunk_read(reader, *args, **kwargs):
                read_sizes.append(kwargs.get("frames"))
                return original_read(reader, *args, **kwargs)

            with mock.patch.object(sf.SoundFile, "read", new=record_chunk_read):
                mapped, mapped_rate, owner = _read(path)
            temporary_path = Path(mapped.filename)
            try:
                self.assertIsInstance(mapped, np.memmap)
                self.assertEqual(mapped_rate, sr)
                self.assertEqual(mapped.shape, expected.shape)
                np.testing.assert_array_equal(mapped, expected)
                self.assertGreater(len(read_sizes), 1)
                self.assertTrue(all(0 < size <= 262144 for size in read_sizes))
            finally:
                _close_audio(mapped, owner)
            self.assertFalse(temporary_path.exists())

    def test_chunked_stereo_correlation_is_stable_with_large_dc_offsets(self):
        sr = 48000
        time = np.arange(250_000, dtype=np.float64) / sr
        shared = np.sin(2.0 * np.pi * 440.0 * time)
        noise = 0.02 * np.random.default_rng(502).normal(size=len(time))
        left = 100_000_000.0 + 0.25 * shared
        right = -200_000_000.0 + 0.50 * shared + noise
        audio = np.column_stack((left, right))

        expected_left_rms = float(np.sqrt(np.mean(left * left)))
        expected_right_rms = float(np.sqrt(np.mean(right * right)))
        expected_correlation = float(np.corrcoef(left, right)[0, 1])
        actual_left_rms, actual_right_rms, actual_correlation = (
            _stereo_statistics(audio, chunk_frames=997)
        )

        self.assertAlmostEqual(actual_left_rms / expected_left_rms, 1.0, places=14)
        self.assertAlmostEqual(actual_right_rms / expected_right_rms, 1.0, places=14)
        self.assertAlmostEqual(
            actual_correlation, expected_correlation, places=9
        )

    def test_decoded_event_limit_rejects_before_creating_temporary_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "oversized.wav"
            path.write_bytes(b"metadata fixture")
            fake_info = type(
                "AudioInfo", (),
                {"subtype": "PCM_24", "samplerate": 48000,
                 "frames": 1000, "channels": 2},
            )()
            with (
                mock.patch(
                    "measurement_engine.acoustic_features.sf.info",
                    return_value=fake_info,
                ),
                mock.patch(
                    "measurement_engine.acoustic_features.tempfile.TemporaryDirectory"
                ) as create_temporary,
            ):
                with self.assertRaisesRegex(ValueError, "exceeding"):
                    _read(path, max_output_bytes=1024)
                create_temporary.assert_not_called()

    def test_keyboard_interrupt_cleans_partial_event_memmap(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = root / "cancelled.wav"
            sf.write(path, np.zeros((4096, 2), dtype=np.float64), 48000,
                     format="WAV", subtype="DOUBLE")

            original_temporary_directory = tempfile.TemporaryDirectory
            owners = []

            def capture_temporary_directory(*args, **kwargs):
                owner = original_temporary_directory(*args, **kwargs)
                owners.append(owner)
                return owner

            def interrupt_read(reader, *args, **kwargs):
                raise KeyboardInterrupt("simulated cancellation")

            with (
                mock.patch(
                    "measurement_engine.acoustic_features.tempfile.TemporaryDirectory",
                    side_effect=capture_temporary_directory,
                ),
                mock.patch.object(sf.SoundFile, "read", new=interrupt_read),
            ):
                with self.assertRaises(KeyboardInterrupt):
                    _read(path)

            self.assertEqual(len(owners), 1)
            self.assertFalse(Path(owners[0].name).exists())

    def test_non_finite_event_audio_cleans_partial_memmap_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = root / "non-finite.wav"
            audio = np.zeros((4096, 2), dtype=np.float64)
            audio[2000, 0] = np.nan
            sf.write(path, audio, 48000, format="WAV", subtype="DOUBLE")

            original_temporary_directory = tempfile.TemporaryDirectory
            owners = []

            def capture_temporary_directory(*args, **kwargs):
                owner = original_temporary_directory(*args, **kwargs)
                owners.append(owner)
                return owner

            with mock.patch(
                "measurement_engine.acoustic_features.tempfile.TemporaryDirectory",
                side_effect=capture_temporary_directory,
            ):
                with self.assertRaisesRegex(ValueError, "non-finite"):
                    _read(path)

            self.assertEqual(len(owners), 1)
            self.assertFalse(Path(owners[0].name).exists())

    def test_event_path_and_bytes_measurements_are_equivalent(self):
        sr = 48000
        time = np.arange(sr, dtype=np.float64) / sr
        local = np.maximum(0.0, time - 0.04)
        envelope = np.exp(-local * 18.0) * (time >= 0.04)
        audio = envelope * (
            0.45 * np.sin(2.0 * np.pi * 930.0 * local)
            + 0.10 * np.random.default_rng(177).normal(size=len(time))
        )
        payload = encode(audio, sr)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "pedal.wav"
            path.write_bytes(payload)
            by_path = analyze_event(path, "pedal_sustain_down")
        by_bytes = analyze_event(payload, "pedal_sustain_down")
        self.assertAlmostEqual(
            by_path["peak_rms"], by_bytes["peak_rms"], places=14
        )
        self.assertAlmostEqual(
            by_path["stereo_correlation"], by_bytes["stereo_correlation"], places=14
        )
        self.assertEqual(by_path["envelope"], by_bytes["envelope"])
        self.assertEqual(by_path["band_gains"], by_bytes["band_gains"])

    def test_event_capture_becomes_scalar_transient_model(self):
        sr = 48000
        time = np.arange(sr, dtype=np.float64) / sr
        local = np.maximum(0.0, time - 0.04)
        envelope = np.exp(-local * 18.0) * (time >= 0.04)
        rng = np.random.default_rng(77)
        audio = envelope * (
            0.45 * np.sin(2.0 * np.pi * 930.0 * local) +
            0.10 * rng.normal(size=len(time))
        )
        payload = encode(audio, sr)
        model = analyze_event(payload, "pedal_sustain_down")
        self.assertEqual(model["event_type"], "pedal_sustain_down")
        self.assertEqual(len(model["envelope"]), len(model["envelope_times_seconds"]))
        self.assertEqual(len(model["band_centers_hz"]), EVENT_BAND_COUNT)
        self.assertEqual(len(model["band_gains"]), EVENT_BAND_COUNT)
        self.assertGreater(model["peak_rms"], 0.01)
        self.assertGreater(model["decay_t20_seconds"], 0.015)
        self.assertIn("modes", model)
        self.assertFalse(model["contains_pcm_audio"])
        self.assertNotIn("pcm", model)

    def test_paired_microphones_measure_level_delay_and_transfer_curve(self):
        sr = 48000
        time = np.arange(sr, dtype=np.float64) / sr
        onset = 0.05
        local = np.maximum(0.0, time - onset)
        source = (time >= onset) * np.exp(-local * 5.0) * (
            0.5 * np.sin(2.0 * np.pi * 440.0 * local) +
            0.25 * np.sin(2.0 * np.pi * 2200.0 * local) +
            0.12 * np.sin(2.0 * np.pi * 7000.0 * local)
        )
        delayed = np.zeros_like(source)
        delayed[48:] = 0.5 * source[:-48]
        result = compare_microphone_captures(encode(source, sr), encode(delayed, sr))
        self.assertAlmostEqual(result["relative_gain_db"], -6.0206, delta=0.5)
        self.assertGreater(result["relative_delay_ms"], 0.0)
        self.assertLess(result["relative_delay_ms"], 5.0)
        self.assertEqual(len(result["relative_band_gain_db"]), EVENT_BAND_COUNT)
        self.assertFalse(result["contains_pcm_audio"])

    def test_paired_microphone_paths_match_in_memory_payloads(self):
        sr = 48000
        time = np.arange(sr, dtype=np.float64) / sr
        onset = 0.05
        local = np.maximum(0.0, time - onset)
        source = (time >= onset) * np.exp(-local * 5.0) * (
            0.5 * np.sin(2.0 * np.pi * 440.0 * local)
            + 0.25 * np.sin(2.0 * np.pi * 2200.0 * local)
            + 0.12 * np.sin(2.0 * np.pi * 7000.0 * local)
        )
        delayed = np.zeros_like(source)
        delayed[48:] = 0.5 * source[:-48]
        reference_payload = encode(source, sr)
        target_payload = encode(delayed, sr)
        expected = compare_microphone_captures(reference_payload, target_payload)
        with tempfile.TemporaryDirectory() as directory:
            reference_path = Path(directory) / "close.wav"
            target_path = Path(directory) / "room.wav"
            reference_path.write_bytes(reference_payload)
            target_path.write_bytes(target_payload)
            actual = compare_microphone_captures(reference_path, target_path)
        for field in (
            "relative_gain_db", "relative_delay_ms", "correlation",
        ):
            self.assertAlmostEqual(actual[field], expected[field], places=12)
        np.testing.assert_allclose(
            actual["relative_band_gain_db"],
            expected["relative_band_gain_db"],
            rtol=0.0,
            atol=1e-12,
        )

    def test_invalid_event_type_is_rejected(self):
        sr = 48000
        audio = np.zeros(sr // 4, dtype=np.float32)
        with self.assertRaises(ValueError):
            analyze_event(encode(audio, sr), "unknown")


if __name__ == "__main__":
    unittest.main()

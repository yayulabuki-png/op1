"""Regression tests for parameter-only transient and microphone measurement."""
from __future__ import annotations

import io
import unittest

import numpy as np
import soundfile as sf

from measurement_engine.acoustic_features import (
    EVENT_BAND_COUNT,
    analyze_event,
    compare_microphone_captures,
)


def encode(audio: np.ndarray, sample_rate: int) -> bytes:
    stream = io.BytesIO()
    sf.write(stream, audio.astype(np.float32), sample_rate,
             format="WAV", subtype="PCM_24")
    return stream.getvalue()


class AcousticFeatureTests(unittest.TestCase):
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

    def test_invalid_event_type_is_rejected(self):
        sr = 48000
        audio = np.zeros(sr // 4, dtype=np.float32)
        with self.assertRaises(ValueError):
            analyze_event(encode(audio, sr), "unknown")


if __name__ == "__main__":
    unittest.main()

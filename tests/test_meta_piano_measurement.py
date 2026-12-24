import importlib.util
import unittest
from pathlib import Path

import numpy as np


SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "generate_meta_piano_data.py"
SPEC = importlib.util.spec_from_file_location("meta_piano_measurement", SCRIPT)
MEASUREMENT = importlib.util.module_from_spec(SPEC)
assert SPEC is not None and SPEC.loader is not None
SPEC.loader.exec_module(MEASUREMENT)


class PartialCurveActivityTests(unittest.TestCase):
    def test_zero_and_subthreshold_curves_are_inactive(self):
        self.assertFalse(MEASUREMENT.partial_curve_has_energy(
            np.zeros(len(MEASUREMENT.PARTIAL_TIMES), dtype=np.float64)))
        self.assertFalse(MEASUREMENT.partial_curve_has_energy(
            np.full(len(MEASUREMENT.PARTIAL_TIMES), 2e-6, dtype=np.float64)))

    def test_curve_above_energy_threshold_is_active(self):
        self.assertTrue(MEASUREMENT.partial_curve_has_energy(
            np.full(len(MEASUREMENT.PARTIAL_TIMES), 3e-6, dtype=np.float64)))
        one_peak = np.zeros(len(MEASUREMENT.PARTIAL_TIMES), dtype=np.float64)
        one_peak[0] = 1.1e-5
        self.assertTrue(MEASUREMENT.partial_curve_has_energy(one_peak))


class AdaptiveFftWindowTests(unittest.TestCase):
    def test_bass_uses_longer_amplitude_window_than_treble(self):
        bass_amplitude, bass_frequency = MEASUREMENT.partial_analysis_windows(27.5)
        treble_amplitude, treble_frequency = MEASUREMENT.partial_analysis_windows(4186.0)
        self.assertAlmostEqual(bass_amplitude, MEASUREMENT.TRACK_WINDOW_SECONDS)
        self.assertAlmostEqual(treble_amplitude, MEASUREMENT.MIN_PARTIAL_WINDOW_SECONDS)
        self.assertGreater(bass_frequency, treble_frequency)
        self.assertLessEqual(treble_frequency, 0.55)

    def test_short_treble_window_retains_a_valid_fft_profile(self):
        sample_rate = 48000
        duration = MEASUREMENT.MIN_PARTIAL_WINDOW_SECONDS
        time = np.arange(int(sample_rate * duration)) / sample_rate
        signal = np.sin(2.0 * np.pi * 2000.0 * time)
        profile = MEASUREMENT.fft_profile(
            signal, sample_rate, 0.5 * duration, duration)
        self.assertIsNotNone(profile)
        freqs, amplitude = profile[0], profile[1]
        measured_peak = freqs[int(np.argmax(amplitude))]
        self.assertAlmostEqual(measured_peak, 2000.0, delta=25.0)


class PrecisionFrequencyRefinementTests(unittest.TestCase):
    def test_fundamental_frequency_error_is_at_least_halved(self):
        sample_rate = 48000
        duration = 2.4
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        old_errors = []
        refined_errors = []

        # Deterministic inharmonic piano-like tones exercise bass through treble,
        # with independent partial phases and low-level broadband noise.
        for midi_note in (36, 48, 60, 72, 84):
            fundamental = (
                440.0 * 2.0 ** ((midi_note - 69) / 12.0) *
                2.0 ** (0.173 / 1200.0)
            )
            rng = np.random.default_rng(1000 + midi_note)
            signal = np.zeros_like(time)
            for harmonic in range(1, 14):
                frequency = fundamental * harmonic * np.sqrt(
                    1.0 + 0.0007 * (harmonic * harmonic - 1)
                )
                amplitude = 0.8 / (harmonic ** 1.25)
                decay = 0.7 / (1.0 + 0.04 * harmonic)
                phase = rng.uniform(-np.pi, np.pi)
                signal += amplitude * np.sin(
                    2.0 * np.pi * frequency * time + phase
                ) * np.exp(-time / decay)
            signal += rng.normal(0.0, 1e-4, len(time))

            window = float(np.clip(48.0 / fundamental, 0.24, 1.50))
            centre = 0.9
            profile = MEASUREMENT.fft_profile(
                signal, sample_rate, centre, window
            )
            self.assertIsNotNone(profile)
            freqs, amplitudes = profile[0], profile[1]
            coarse = MEASUREMENT.peak_in_band(
                freqs, amplitudes, fundamental,
                max(4.0, fundamental * 0.075),
            )
            self.assertIsNotNone(coarse)
            old_frequency = coarse[0]
            stop_s = min(duration, centre + 0.5 * window)
            refined_frequency = MEASUREMENT.refine_frequency_peak(
                signal, sample_rate, profile[5], stop_s, old_frequency,
                search_hz=max(2.0 / (stop_s - profile[5]), 0.5),
            )

            old_errors.append(abs(old_frequency - fundamental))
            refined_errors.append(abs(refined_frequency - fundamental))

        self.assertTrue(all(error > 0.0 for error in old_errors))
        self.assertTrue(all(
            refined <= old * 0.5 + 1e-9
            for old, refined in zip(old_errors, refined_errors)
        ))
        self.assertLessEqual(
            float(np.median(refined_errors)),
            0.5 * float(np.median(old_errors)),
        )


class PartialDecayFitTests(unittest.TestCase):
    def setUp(self):
        self.times = np.asarray(MEASUREMENT.PARTIAL_TIMES, dtype=np.float64)
        self.flat_envelope = np.ones_like(self.times)

    def test_recovers_exponential_t20(self):
        expected_t20 = 1.2
        amplitude = np.power(10.0, -self.times / expected_t20)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.5
        )
        self.assertTrue(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertAlmostEqual(measured, expected_t20, delta=1e-6)

    def test_non_decaying_curve_uses_fallback(self):
        amplitude = np.linspace(0.8, 1.0, len(self.times))
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.75
        )
        self.assertFalse(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertEqual(measured, 2.75)

    def test_insufficient_points_uses_fallback(self):
        amplitude = np.zeros_like(self.times)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=3.1
        )
        self.assertFalse(fitted)
        self.assertLess(points, 4)
        self.assertEqual(measured, 3.1)

    def test_decay_fit_is_clamped(self):
        expected_t20 = 40.0
        amplitude = np.power(10.0, -self.times / expected_t20)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.5
        )
        self.assertTrue(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertEqual(measured, 18.0)


    def test_soundboard_fallback_returns_24_valid_modes(self):
        modes = MEASUREMENT.select_body_modes([])
        self.assertEqual(len(modes), MEASUREMENT.BODY_MODE_COUNT)
        self.assertEqual(modes, sorted(modes))
        self.assertTrue(all(np.isfinite(mode) and mode > 0.0 for mode in modes))
        self.assertTrue(all(
            (modes[i + 1] - modes[i]) >= 22.0
            for i in range(len(modes) - 1)
        ))


if __name__ == "__main__":
    unittest.main(verbosity=2)

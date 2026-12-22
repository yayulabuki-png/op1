import importlib.util
import unittest
from pathlib import Path

import numpy as np


SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "generate_meta_piano_data.py"
SPEC = importlib.util.spec_from_file_location("meta_piano_measurement", SCRIPT)
MEASUREMENT = importlib.util.module_from_spec(SPEC)
assert SPEC is not None and SPEC.loader is not None
SPEC.loader.exec_module(MEASUREMENT)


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


if __name__ == "__main__":
    unittest.main(verbosity=2)
